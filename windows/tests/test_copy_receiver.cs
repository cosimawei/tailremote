using System;
using System.IO;
using System.Threading;

using System.Windows.Forms;
internal class TestReceiver {
    [STAThread]
    static int Main(string[] args) {
        try {return Run(args);}
        catch(Exception ex) {Console.Error.WriteLine(ex);return 4;}
    }
    static int Run(string[] args) {
        Application.EnableVisualStyles();
        Application.SetCompatibleTextRenderingDefault(false);
        DataObject captured=null;
        int published=0;
        int ticks=0,code=5;
        using(var receiver=new CopyReceiver(args[0],args[1],data=>{captured=data;published++;}))
        using(var timer=new System.Windows.Forms.Timer { Interval=200 }) {
            timer.Tick+=(s,e)=>{
                if(++ticks>50) {receiver.ExitThread();return;}
                if(ticks<10 || captured==null) return;
                receiver.Recover(false);
                if(published!=2) {code=6;receiver.ExitThread();return;}
                var drop=captured.GetFileDropList();
                if(drop.Count==2 && File.ReadAllText(drop[0])=="hello" &&
                        File.ReadAllText(Path.Combine(drop[1],"sub.txt"))=="hello") code=0;
                receiver.ExitThread();
            };
            timer.Start();
            Application.Run(receiver);
        }
        return code;
    }
}
