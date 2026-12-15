using System;
using System.IO;
using System.Linq;
using System.Threading;
using System.Drawing;
using System.Windows.Forms;
using System.Security.Cryptography;
using Job=FileClient.Job;
internal class TestFiles {
    static void Check(bool ok) { if(!ok) throw new Exception("check failed"); }
    static string Hash(string name) {
        using(var file=File.OpenRead(name))
        using(var sha=SHA256.Create()) return Convert.ToBase64String(sha.ComputeHash(file));
    }
    [STAThread]
    static int Main(string[] args) {
        try { Test(args); return 0; }
        catch(Exception ex) {Console.Error.WriteLine(ex);return 1;}
    }
    static void Test(string[] args) {
        var client=new FileClient(args[0]);
        var local=args[1];
        var remote=client.List(false,"").First(x=>x.name=="下载").path;
        var folder=client.Mkdir(false,remote,"示例 + 目录",true);
        var local2=client.Mkdir(true,local,"接收",true);
        Check(client.List(true,"").Any(x=>x.name=="桌面"));
        Check(FileWindow.Placement(new Rectangle(-1920,0,1920,1032))==new Rectangle(-1690,103,1459,825));
        Check(FileWindow.Placement(new Rectangle(0,0,800,480))==new Rectangle(0,0,800,480));
        foreach(string bad in new[]{"..","a\\b","C:evil","\\evil","CON.txt","a/b"}) {
            try { FileClient.Child(local,bad); throw new Exception("unsafe name"); } catch(IOException) {}
        }
        foreach(int n in new[]{72000000,0}) {
            var file="测试 + "+n+".bin";
            var data=new byte[n]; new Random(123).NextBytes(data);
            File.WriteAllBytes(Path.Combine(local,file),data);
            var entry=client.List(true,local).First(x=>x.name==file);
            var up=new Job{upload=true,file=entry,from=local,to=folder};
            if(n>0) Interrupt(client,up);
            client.Transfer(up,CancellationToken.None);
            var received=client.List(false,folder).First(x=>x.name==file);
            File.WriteAllText(Path.Combine(local2,file),"keep");
            var down=new Job{file=received,from=folder,to=local2};
            if(n>0) Interrupt(client,down);
            client.Transfer(down,CancellationToken.None);
            Check(File.ReadAllText(Path.Combine(local2,file))=="keep");
            Check(Hash(down.output)==Hash(Path.Combine(local,file)));
            Console.WriteLine("roundtrip OK "+n);
        }
        client.Mkdir(false,folder,"空文件夹",true);
        string staged=client.Mkdir(true,local,"反向复制",true);
        var selection=new[] {
            new Entry {name="测试 + 0.bin",size=0,path=folder},
            new Entry {name=Path.GetFileName(folder),dir=true,path=remote}
        };
        var results=CopyReceiver.Stage(client,selection,staged,CancellationToken.None);
        var drop=CopyReceiver.FileData(results).GetFileDropList();
        Check(drop.Count==2 && File.Exists(drop[0]) && Directory.Exists(drop[1]));
        Check(CopyReceiver.Matches(drop,CopyReceiver.FileData(results).GetFileDropList()));
        Check(!CopyReceiver.Matches(drop,CopyReceiver.FileData(new[]{results[0]}).GetFileDropList()));
        Check(!CopyReceiver.Matches(drop,CopyReceiver.FileData(new[]{results[1],results[0]}).GetFileDropList()));
        Check(Directory.Exists(Path.Combine(drop[1],"空文件夹")));
        Check(Hash(Path.Combine(drop[1],"测试 + 72000000.bin"))==Hash(Path.Combine(local,"测试 + 72000000.bin")));
        Console.WriteLine("reverse file drop verified");
        Application.EnableVisualStyles();
        using(var window=new FileWindow(args[0],IntPtr.Zero)) {
            window.Opacity=0;window.ShowInTaskbar=false;
            window.Show();
            window.Size=new Size(1459,825);
            var fields=All(window).OfType<TextBox>().ToArray();
            for(int i=0;i<150 && fields.Any(t=>t.Text.Length==0);i++) {Application.DoEvents();Thread.Sleep(20);}
            Check(fields.Length==2 && fields.Any(t=>t.Text==remote) && fields.Any(t=>t.Text==Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory)));
            foreach(var v in All(window).OfType<ListView>()) {
                if(v.Columns.Count!=3) continue;
                v.Items.Clear();
                v.Items.Add(new ListViewItem(new[]{"资料","2026-12-14 10:22","文件夹"},0));
                v.Items.Add(new ListViewItem(new[]{"测试文件.bin","2026-12-14 10:22","68.66 MiB"},1));
            }
            foreach(var t in fields) t.Text="C:\\Example";
            Application.DoEvents();
            using(var bmp=new Bitmap(window.Width,window.Height)) {
                window.DrawToBitmap(bmp,window.ClientRectangle);
                bmp.Save(args[2],System.Drawing.Imaging.ImageFormat.Png);
            }
        }
    }
    static System.Collections.Generic.IEnumerable<Control> All(Control c) {
        foreach(Control child in c.Controls) {
            yield return child;
            foreach(var item in All(child)) yield return item;
        }
    }
    static void Interrupt(FileClient client,Job job) {
        using(var cancel=new CancellationTokenSource()) {
            var worker=System.Threading.Tasks.Task.Run(()=>client.Transfer(job,cancel.Token));
            while(Interlocked.Read(ref job.done)<4000000 && !worker.IsCompleted) Thread.Sleep(1);
            cancel.Cancel();
            try { worker.Wait(); } catch(AggregateException) {}
            Console.WriteLine("pause "+job.done);
            Check(job.done>0 && job.done<job.file.size);
            Thread.Sleep(300);
        }
    }
}
