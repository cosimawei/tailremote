using System;
using System.Collections.Specialized;
using System.Drawing;
using System.IO;
using System.Net;
using System.Runtime.InteropServices;
using System.Threading;
using System.Threading.Tasks;
using System.Windows.Forms;

// 每次由面板配对一个浏览器会话。文件仅写入本次独立缓存，不自动打开。
internal sealed class CopyReceiver : ApplicationContext {
    readonly FileClient client;
    readonly string channel,device;
    readonly Notice notice;
    readonly bool testing;
    string[] lastFiles;
    string lastDirectory;
    uint publishedSequence;
    DateTime verifyUntil;
    // 不占用系统托盘，不抢走资源管理器或远控窗口的键盘焦点。
    sealed class Notice : Form {
        readonly Label message=new Label();
        readonly Button cancel,again,folder;
        readonly System.Windows.Forms.Timer timeout=new System.Windows.Forms.Timer {Interval=16000};
        protected override bool ShowWithoutActivation {get{return true;}}
        protected override CreateParams CreateParams {
            get {var cp=base.CreateParams; cp.ExStyle|=0x08000080; return cp;}
        }
        Button ActionButton(string title,int x,int width,Action click) {
            var button=new Button {Text=title,FlatStyle=FlatStyle.Flat,TabStop=false,
                ForeColor=Color.FromArgb(28,74,137),BackColor=Color.FromArgb(235,243,255)};
            button.FlatAppearance.BorderSize=0;
            button.SetBounds(x,80,width,30);
            button.Click+=(s,e)=>click();
            Controls.Add(button);
            return button;
        }
        internal Notice(CopyReceiver owner) {
            FormBorderStyle=FormBorderStyle.None;
            ShowInTaskbar=false; TopMost=true; StartPosition=FormStartPosition.Manual;
            BackColor=Color.White;
            Font=new Font("Microsoft YaHei UI",9F);
            ClientSize=new Size(394,124);
            var title=new Label {Text="TailRemote  ·  "+owner.device,ForeColor=Color.FromArgb(33,75,137),AutoEllipsis=true};
            title.SetBounds(14,10,310,22); Controls.Add(title);
            message.SetBounds(14,34,366,42); message.AutoEllipsis=true; Controls.Add(message);
            again=ActionButton("重新复制",14,90,()=>owner.Recover(false));
            folder=ActionButton("打开目录",112,90,()=>owner.Recover(true));
            cancel=ActionButton("取消本次接收",14,150,()=>{if(owner.active!=null)owner.active.Cancel();});
            ActionButton("停止接收并退出",238,142,()=>owner.ExitThread());
            ActionButton("×",344,36,()=>Hide()).Top=4;
            timeout.Tick+=(s,e)=>{timeout.Stop(); Hide();};
            using(var g=CreateGraphics()) Scale(new SizeF(g.DpiX/96f,g.DpiY/96f));
        }
        internal void Display(string text,bool busy,bool recover,bool warning) {
            message.Text=text;
            message.ForeColor=warning?Color.DarkRed:Color.FromArgb(30,40,54);
            cancel.Visible=busy; again.Visible=folder.Visible=!busy && recover;
            var area=Screen.FromPoint(Cursor.Position).WorkingArea;
            Location=new Point(area.Right-Width-16,area.Bottom-Height-16);
            if(!Visible) Show();
            timeout.Stop(); if(!busy) timeout.Start();
        }
        protected override void Dispose(bool disposing) {
            if(disposing) timeout.Dispose();
            base.Dispose(disposing);
        }
    }
    readonly System.Windows.Forms.Timer timer=new System.Windows.Forms.Timer();
    CancellationTokenSource active;
    DateTime started;
    bool announced;
    string pendingState;
    DateTime expires=DateTime.UtcNow.AddMinutes(2);
    bool polling,paired,disposed,warned;
    readonly DateTime warnAt=DateTime.UtcNow.AddSeconds(12);
    void PairingError(string reason) {
        if(paired || warned || DateTime.UtcNow<warnAt) return;
        warned=true;
        Notify("文件接收器未连接（"+reason+"）。请关闭旧远控窗口，从主面板重新连接。",ToolTipIcon.Warning);
    }
    [DllImport("user32.dll")]
    static extern uint GetClipboardSequenceNumber();

    readonly Action<DataObject> publish;
    internal CopyReceiver(string url,string id,Action<DataObject> publishFiles=null) {
        testing=publishFiles!=null;
        publish=publishFiles ?? PublishFiles;
        client=new FileClient(url);
        device=new Uri(url).Host.Split('.')[0];
        channel=id;
        notice=new Notice(this);
        timer.Interval=600;
        timer.Tick+=Poll;
        timer.Start();
    }
    internal static bool Matches(StringCollection expected,StringCollection actual) {
        if(expected.Count==0 || expected.Count!=actual.Count) return false;
        for(int i=0;i<expected.Count;i++)
            if(!String.Equals(expected[i],actual[i],StringComparison.OrdinalIgnoreCase)) return false;
        return true;
    }
    static void PublishFiles(DataObject data) {
        var expected=data.GetFileDropList();
        Clipboard.SetDataObject(data,true,10,60);
        if(!Matches(expected,Clipboard.GetFileDropList()))
            throw new IOException("Windows 未保留完整文件列表");
    }
    protected override void Dispose(bool disposing) {
        if(disposing && !disposed) {
            disposed=true;
            timer.Dispose();
            if(active!=null) active.Cancel();
            notice.Dispose();
        }
        base.Dispose(disposing);
    }
    void Notify(string message,ToolTipIcon type=ToolTipIcon.Info) {
        if(!testing && !disposed) notice.Display(message,pendingState=="receiving",lastFiles!=null,type==ToolTipIcon.Warning);
    }
    void PublishLast() {
        publish(FileData(lastFiles));
        publishedSequence=GetClipboardSequenceNumber();
        verifyUntil=DateTime.UtcNow.AddSeconds(3);
        pendingState="ready";
        // 成功后静默收起进度或恢复提示，不打断本机操作。
        if(!disposed) notice.Hide();
    }
    internal void Recover(bool open) {
        if(lastFiles==null || active!=null || disposed) return;
        try {
            FileClient.CheckLocal(lastDirectory);
            if(open) {
                System.Diagnostics.Process.Start("explorer.exe","\""+lastDirectory+"\"");
                return;
            }
            foreach(var path in lastFiles)
                if((File.GetAttributes(path)&FileAttributes.ReparsePoint)!=0) throw new IOException("文件已变化");
            PublishLast();
        } catch(Exception ex) { Notify("无法恢复："+ex.Message,ToolTipIcon.Warning); }
    }
    void CheckPublished(uint current) {
        if(testing || active!=null || DateTime.UtcNow>=verifyUntil || current==publishedSequence) return;
        try {
            if(Matches(FileData(lastFiles).GetFileDropList(),Clipboard.GetFileDropList())) {
                publishedSequence=current;
                return;
            }
        } catch(ExternalException) { return; }
        verifyUntil=DateTime.MinValue;
        pendingState="changed";
        Notify("剪贴板已变化。文件仍在本机，可点“重新复制”后粘贴。",ToolTipIcon.Warning);
    }
    async void Poll(object sender,EventArgs args) {
        if(polling) return;
        polling=true;
        uint before=GetClipboardSequenceNumber();
        try {
            CheckPublished(before);
            var state=pendingState;
            var result=await Task.Run(()=>client.Copied(channel,state));
            if(disposed) return;
            if(pendingState==state) pendingState=null;
            if(!paired) {
                await Task.Run(()=>{
                    try {
                        var root=CacheRoot();
                        if(Directory.Exists(root)) {FileClient.CheckLocal(root); CleanOld(root);}
                    } catch(IOException) {} catch(UnauthorizedAccessException) {}
                });
            }
            if(!paired && warned) Notify("文件接收器已恢复连接。");
            paired=true; expires=DateTime.UtcNow.AddSeconds(45);
            if(!String.IsNullOrEmpty(result.error)) {
                if(active!=null) active.Cancel();
                pendingState="failed";
                Notify(result.error,ToolTipIcon.Warning);
            } else if(result.entries!=null && result.entries.Length>0) {
                if(active!=null) active.Cancel();
                started=DateTime.UtcNow; announced=false;
                Receive(result.entries,before);
            } else if(active!=null && !announced && (DateTime.UtcNow-started).TotalSeconds>1) {
                announced=true;
                pendingState="receiving";
                Notify("正在接收远端文件，接收完成后此窗口会自动关闭。");
            }
        } catch(WebException ex) {
            using(var response=ex.Response as HttpWebResponse) {
                PairingError(response==null ? ex.Status.ToString() : "HTTP "+(int)response.StatusCode);
                if(response!=null && response.StatusCode==HttpStatusCode.NotFound && paired && active!=null)
                    active.Cancel();
            }
            if(DateTime.UtcNow>expires && active==null) ExitThread();
        } catch(Exception ex) {
            PairingError(ex.GetType().Name);
            if(DateTime.UtcNow>expires && active==null) ExitThread();
        } finally { polling=false; }
    }
    internal static string CacheRoot() {
        return Path.Combine(Path.GetTempPath(),"TailRemoteReceived");
    }
    static void CleanOld(string root) {
        foreach(var path in Directory.EnumerateDirectories(root,"copy-*")) {
            Guid id;
            if(!Guid.TryParseExact(Path.GetFileName(path).Substring(5),"N",out id)) continue;
            try {
                if(Directory.GetLastWriteTimeUtc(path)<DateTime.UtcNow.AddDays(-2) &&
                   (File.GetAttributes(path)&FileAttributes.ReparsePoint)==0) Directory.Delete(path,true);
            } catch(IOException) {} catch(UnauthorizedAccessException) {}
        }
    }
    internal static string[] Stage(FileClient client,Entry[] items,string dir,CancellationToken token) {
        var files=new string[items.Length];
        for(int i=0;i<items.Length;i++) {
            token.ThrowIfCancellationRequested();
            var source=FileClient.DirectoryPath(items[i].path);
            if(source=="") throw new IOException("源目录无效");
            files[i]=Fetch(client,items[i],source,dir,token,0);
        }
        token.ThrowIfCancellationRequested();
        return files;
    }
    static string Fetch(FileClient client,Entry file,string source,string dest,CancellationToken token,int depth) {
        token.ThrowIfCancellationRequested();
        if(depth>128) throw new IOException("文件夹嵌套过深");
        string path=FileClient.Child(source,file.name);
        if(file.dir) {
            var folder=client.Mkdir(true,dest,file.name,true);
            foreach(var child in client.List(false,path)) Fetch(client,child,path,folder,token,depth+1);
            return folder;
        }
        if(file.size<0 || new DriveInfo(Path.GetPathRoot(dest)).AvailableFreeSpace-64L*1024*1024<file.size)
            throw new IOException("本机临时目录空间不足");
        var job=new FileClient.Job {from=source,to=dest,file=file};
        for(int attempt=0;;attempt++) {
            token.ThrowIfCancellationRequested();
            try { client.Transfer(job,token); return job.output; }
            catch(WebException ex) {
                using(var response=ex.Response) if(response!=null || attempt>=2) throw;
                token.WaitHandle.WaitOne(400);
            }
        }
    }
    internal static DataObject FileData(string[] paths) {
        var files=new StringCollection();
        files.AddRange(paths);
        var data=new DataObject();
        data.SetFileDropList(files);
        data.SetData("Preferred DropEffect",new MemoryStream(BitConverter.GetBytes(1)));
        return data;
    }
    async void Receive(Entry[] items,uint original) {
        var stop=active=new CancellationTokenSource();
        string batch=null;
        bool retained=false;
        try {
            verifyUntil=DateTime.MinValue;
            lastFiles=null;
            lastDirectory=null;
            if(!testing) notice.Hide();
            var paths=await Task.Run(()=>{
                var root=CacheRoot();
                Directory.CreateDirectory(root);
                FileClient.CheckLocal(root);
                batch=client.Mkdir(true,root,"copy-"+Guid.NewGuid().ToString("N"),false);
                return Stage(client,items,batch,stop.Token);
            });
            if(active!=stop || disposed) return;
            stop.Token.ThrowIfCancellationRequested();
            lastFiles=paths;
            lastDirectory=batch;
            retained=true;
            if(GetClipboardSequenceNumber()!=original) {
                pendingState="changed";
                Notify("已接收，本机剪贴板有新内容。需要粘贴时点“重新复制”。",ToolTipIcon.Warning);
                return;
            }
            PublishLast();
        } catch(Exception ex) {
            if(active==stop && !disposed) {
                pendingState=stop.IsCancellationRequested?"cancelled":"failed";
                Notify(stop.IsCancellationRequested?"本次接收已取消。":"接收失败："+ex.Message,ToolTipIcon.Warning);
            }
        } finally {
            if(active==stop && !disposed) active=null;
            stop.Dispose();
            if(!retained && batch!=null) {
                Task cleanup=Task.Run(()=>{try {Directory.Delete(batch,true);} catch(Exception) {}});
            }
        }
    }
}
