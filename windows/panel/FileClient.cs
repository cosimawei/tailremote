using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Net;
using System.Threading;
using System.Web.Script.Serialization;
using System.Runtime.InteropServices;
using System.Text.RegularExpressions;

internal class Entry {
    public string name {get; set;}
    public string path {get; set;}
    public bool dir {get; set;}
    public long size {get; set;}
    public long modified {get; set;}
}
internal class Result {
    public string error {get;set;}
    public Entry[] entries {get; set;}
    public string name {get; set;}
    public long offset {get; set;}
}

internal sealed class FileClient {
    readonly string origin;
    public FileClient(string url) {
        var uri = new Uri(url);
        if ((uri.Scheme != "https" && !(uri.IsLoopback && uri.Scheme == "http")) ||
            uri.UserInfo.Length != 0 || uri.PathAndQuery != "/" || uri.Fragment.Length != 0)
            throw new ArgumentException("设备地址无效");
        origin = uri.GetLeftPart(UriPartial.Authority);
    }
    [DllImport("shell32.dll")]
    static extern int SHGetKnownFolderPath(ref Guid id, uint flags, IntPtr token, out IntPtr path);
    public static Entry[] Roots() {
        var roots = new List<Entry>();
        Action<string,string> add = (name,path) => {
            if (Directory.Exists(path) && path.Length >= 3 && path[1] == ':')
                roots.Add(new Entry {name=name,path=path,dir=true});
        };
        add("桌面", Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory));
        Guid downloads = new Guid("374DE290-123F-4565-9164-39C4925E467B");
        IntPtr p;
        if (SHGetKnownFolderPath(ref downloads,0,IntPtr.Zero,out p)==0) {
            try { add("下载",Marshal.PtrToStringUni(p)); }
            finally { Marshal.FreeCoTaskMem(p); }
        }
        add("文档", Environment.GetFolderPath(Environment.SpecialFolder.MyDocuments));
        foreach (var d in DriveInfo.GetDrives())
            if (d.DriveType==DriveType.Fixed || d.DriveType==DriveType.Removable) add(d.Name,d.Name);
        return roots.ToArray();
    }
    public static string DirectoryPath(string path) {
        path = path.Trim().Replace('/','\\');
        if (path=="" || path=="此电脑") return "";
        if (path.Length==2 && path[1]==':') path+="\\";
        if (!Regex.IsMatch(path,@"^[A-Za-z]:\\") || path.IndexOf(':',2)>=0)
            throw new IOException("请输入完整的本地磁盘路径");
        path=Path.GetFullPath(path);
        return path.Length>3 ? path.TrimEnd('\\') : path;
    }
    public static string Child(string parent,string name) {
        if (String.IsNullOrWhiteSpace(name) || name.EndsWith(".") || name.EndsWith(" ") ||
            name.IndexOfAny(Path.GetInvalidFileNameChars())>=0 ||
            Regex.IsMatch(name,@"^(con|prn|aux|nul|com[0-9¹²³]|lpt[0-9¹²³]) *(?:\.|$)",RegexOptions.IgnoreCase))
            throw new IOException("文件名无效");
        return Path.Combine(parent,name);
    }
    public static void CheckLocal(string folder) {
        for (var d=new DirectoryInfo(folder);d!=null;d=d.Parent)
            if (!d.Exists || (d.Attributes & FileAttributes.ReparsePoint)!=0)
                throw new IOException("目录不存在或为链接，请选择真实目录");
    }
    HttpWebRequest Request(string op,string path="",string name="") {
        var url = origin+"/api/files/"+op;
        if (op!="part") url+="?path="+Uri.EscapeDataString(path)+"&name="+Uri.EscapeDataString(name);
        var r=(HttpWebRequest)WebRequest.Create(url);
        r.Method="POST"; r.Headers["Origin"]=origin; r.AllowAutoRedirect=false;
        r.Proxy=null; r.ContentLength=0; r.AllowWriteStreamBuffering=false;
        r.ServicePoint.Expect100Continue=false;
        r.Timeout=30000; r.ReadWriteTimeout=30000;
        return r;
    }
    static Result Json(HttpWebRequest req) {
        using(var res=(HttpWebResponse)req.GetResponse())
        using(var reader=new StreamReader(res.GetResponseStream())) {
            if(res.StatusCode!=HttpStatusCode.OK) throw new IOException("设备响应异常");
            return new JavaScriptSerializer {MaxJsonLength=33554432}.Deserialize<Result>(reader.ReadToEnd());
        }
    }
    public Result Copied(string channel,string state) {
        var request=Request("copied");
        request.Headers["X-Copy-Channel"]=channel;
        if(!String.IsNullOrEmpty(state)) request.Headers["X-Copy-State"]=state;
        request.Timeout=5000;
        return Json(request);
    }
    public Entry[] List(bool local,string path) {
        if (!local) {
            Entry[] items;
            try { items=Json(Request("list",path)).entries; }
            catch(WebException ex) {
                using(var response=ex.Response as HttpWebResponse) {
                    if(response!=null || (ex.Status!=WebExceptionStatus.ReceiveFailure &&
                        ex.Status!=WebExceptionStatus.KeepAliveFailure && ex.Status!=WebExceptionStatus.ConnectionClosed)) throw;
                }
                var retry=Request("list",path);
                retry.KeepAlive=false;
                items=Json(retry).entries;
            }
            foreach(var item in items) {
                if(path=="") item.path=DirectoryPath(item.path);
                else { Child(path,item.name); item.path=null; }
            }
            return items;
        }
        if(path=="") return Roots();
        CheckLocal(path);
        return new DirectoryInfo(path).EnumerateFileSystemInfos()
            .Where(f=>(f.Attributes & (FileAttributes.System|FileAttributes.ReparsePoint))==0)
            .Select(f=>new Entry {name=f.Name,dir=f is DirectoryInfo,size=f is FileInfo?((FileInfo)f).Length:0,
                modified=new DateTimeOffset(f.LastWriteTimeUtc).ToUnixTimeMilliseconds()}).ToArray();
    }
    [DllImport("kernel32.dll",CharSet=CharSet.Unicode,SetLastError=true)]
    static extern bool CreateDirectory(string path,IntPtr security);
    public string Mkdir(bool local,string path,string name,bool unique) {
        if(local) CheckLocal(path);
        for(int i=0;i<1000;i++) {
            var leaf=i==0?name:name+" ("+i+")";
            string child=Child(path,leaf);
            if(local) {
                if(CreateDirectory(child,IntPtr.Zero)) return child;
                if(Marshal.GetLastWin32Error()!=183) throw new IOException("无法新建目录");
            } else {
                try { Json(Request("mkdir",path,leaf)); return child; }
                catch(WebException ex) {
                    using(var resp=ex.Response as HttpWebResponse)
                        if(resp==null || resp.StatusCode!=HttpStatusCode.Conflict) throw;
                }
            }
            if(!unique) break;
        }
        throw new IOException("同名项目已存在");
    }

    internal sealed class Job {
        public Entry file;
        public bool upload;
        public string from,to,output,temp,etag,id=Guid.NewGuid().ToString("N");
        public long done;
        public bool attempted,complete;
    }
    public void Discard(Job j) {
        if(j.complete) return;
        if(j.upload && j.attempted) {
            var req=Request("part");
            req.Headers["X-Upload-Id"]=j.id; req.Headers["X-Cancel"]="1";
            using(req.GetResponse()) {}
        }
        if(j.temp!=null) File.Delete(j.temp);
    }
    public void Transfer(Job j,CancellationToken token) {
        var buffer=new byte[256*1024];
        if(j.upload) Upload(j,token,buffer); else Download(j,token,buffer);
        j.complete=true;
    }
    void Upload(Job j,CancellationToken token,byte[] buf) {
        CheckLocal(j.from);
        string src=Child(j.from,j.file.name);
        if((File.GetAttributes(src)&FileAttributes.ReparsePoint)!=0) throw new IOException("不能上传链接");
        using(var input=File.Open(src,FileMode.Open,FileAccess.Read,FileShare.Read)) {
            if(input.Length!=j.file.size || new DateTimeOffset(File.GetLastWriteTimeUtc(src)).ToUnixTimeMilliseconds()!=j.file.modified)
                throw new IOException("源文件已变化，请重新选择");
            bool query=j.attempted;
            do {
                token.ThrowIfCancellationRequested();
                var req=Request("part");
                long offset=query?0:j.done;
                long length=query?0:Math.Min(input.Length-offset,64L*1024*1024);
                req.ContentLength=length;
                req.Headers["X-Upload-Id"]=j.id;
                req.Headers["X-Filename"]=Uri.EscapeDataString(j.file.name);
                req.Headers["X-Directory"]=Uri.EscapeDataString(j.to);
                req.Headers["X-Offset"]=offset.ToString();
                req.Headers["X-Total"]=input.Length.ToString();
                if(query) req.Headers["X-Query"]="1";
                j.attempted=true;
                using(token.Register(req.Abort)) {
                    if(length>0) using(var stream=req.GetRequestStream()) {
                        input.Position=offset;
                        while(length>0) {
                            token.ThrowIfCancellationRequested();
                            int n=input.Read(buf,0,(int)Math.Min(length,buf.Length));
                            if(n==0) throw new EndOfStreamException();
                            stream.Write(buf,0,n); j.done+=n; length-=n;
                        }
                    }
                    Result result;
                    try { result=Json(req); }
                    catch(WebException ex) {
                        using(var response=ex.Response as HttpWebResponse) {
                            if(!query || response==null || response.StatusCode!=HttpStatusCode.Gone) throw;
                        }
                        j.done=0; query=false; continue;
                    }
                    if(result.offset<0 || result.offset>input.Length || (!query && result.offset!=j.done))
                        throw new IOException("上传断点不一致");
                    j.done=result.offset; query=false;
                    if(j.done==input.Length) { j.output=Child(j.to,result.name); return; }
                }
            } while(true);
        }
    }
    void Download(Job j,CancellationToken token,byte[] buf) {
        CheckLocal(j.to);
        Child(j.to,j.file.name);
        var req=Request("read",j.from,j.file.name);
        if(j.done>0 && j.done<j.file.size && !String.IsNullOrEmpty(j.etag)) {
            req.AddRange(j.done); req.Headers["If-Range"]=j.etag;
        }
        using(token.Register(req.Abort))
        using(var response=(HttpWebResponse)req.GetResponse()) {
            if(response.StatusCode==HttpStatusCode.OK) {
                j.done=0; j.etag=response.Headers["ETag"];
            } else if(response.StatusCode!=HttpStatusCode.PartialContent || j.etag!=response.Headers["ETag"])
                throw new IOException("下载断点无效");
            if(response.ContentLength!=j.file.size-j.done) throw new IOException("源文件已变化，请重新选择");
            string tmp=j.temp??Child(j.to,".tailremote-"+j.id+".part");
            if(j.temp!=null && (File.GetAttributes(tmp)&FileAttributes.ReparsePoint)!=0) throw new IOException("临时文件无效");
            using(var dst=new FileStream(tmp,j.temp==null?FileMode.CreateNew:FileMode.Open,FileAccess.Write,FileShare.None))
            using(var src=response.GetResponseStream()) {
                j.temp=tmp;
                if(dst.Length<j.done) throw new IOException("临时文件不完整");
                dst.SetLength(j.done); dst.Position=j.done;
                int n;
                while((n=src.Read(buf,0,buf.Length))>0) {
                    token.ThrowIfCancellationRequested();
                    dst.Write(buf,0,n); j.done+=n;
                }
                if(j.done!=j.file.size) throw new IOException("下载中断");
            }
        }
        for(int i=0;i<1000;i++) {
            string name=j.file.name;
            if(i>0) name=Path.GetFileNameWithoutExtension(name)+" ("+i+")"+Path.GetExtension(name);
            var output=Child(j.to,name);
            try { File.Move(j.temp,output); j.temp=null; j.output=output; return; }
            catch(IOException) { if(!File.Exists(output) && !Directory.Exists(output)) throw; }
        }
        throw new IOException("同名文件过多");
    }
}
