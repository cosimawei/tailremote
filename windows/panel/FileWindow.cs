using System;
using System.Collections.Generic;
using System.Drawing;
using System.IO;
using System.Linq;
using System.Net;
using System.Threading;
using System.Threading.Tasks;
using System.Windows.Forms;
using Job = FileClient.Job;
[assembly:System.Reflection.AssemblyVersion("2.1.2.0")]

internal sealed class FileWindow : Form {
    readonly FileClient client;
    readonly Color blue=Color.FromArgb(34,101,220), ink=Color.FromArgb(25,47,80);
    readonly Label status=new Label(), queueTitle=new Label();
    readonly TableLayoutPanel page=new TableLayoutPanel();
    readonly ListView queue=new ListView();
    readonly System.Windows.Forms.Timer ticker=new System.Windows.Forms.Timer {Interval=400};
    readonly List<TransferRow> tasks=new List<TransferRow>();
    readonly Pane left,right;
    readonly IntPtr parentHandle;
    readonly float scale;
    int planning;
    bool closing;
    int Px(int value) { return (int)Math.Round(value*scale); }
    static string SizeText(long n) {
        string[] units={"B","KiB","MiB","GiB","TiB","PiB"};
        double v=n; int i=0;
        while(v>=1024 && i<units.Length-1) { v/=1024; i++; }
        return v.ToString(i==0?"0":"0.##")+" "+units[i];
    }
    internal static Rectangle Placement(Rectangle area) {
        int width=Math.Min(area.Width,Math.Max(960,(int)(area.Width*.76)));
        int height=Math.Min(area.Height,Math.Max(580,(int)(area.Height*.8)));
        return new Rectangle(area.X+(area.Width-width)/2,area.Y+(area.Height-height)/2,width,height);
    }
    void PositionWindow() {
        var area=Screen.FromHandle(parentHandle).WorkingArea;
        MinimumSize=new Size(Math.Min(area.Width,Px(850)),Math.Min(area.Height,Px(560)));
        Bounds=Placement(area);
        CenterIn(area);
    }
    void CenterIn(Rectangle area) {
        Location=new Point(area.Left+(area.Width-Width)/2,area.Top+(area.Height-Height)/2);
    }
    internal FileWindow(string url,IntPtr parent) {
        client=new FileClient(url);
        parentHandle=parent;
        StartPosition=FormStartPosition.Manual;
        AutoScaleMode=AutoScaleMode.None;
        Bounds=Placement(Screen.FromHandle(parent).WorkingArea);
        using(var g=CreateGraphics()) scale=g.DpiX/96f;
        Font=new Font("Microsoft YaHei UI",9);
        Icon=Icon.ExtractAssociatedIcon(Application.ExecutablePath);
        Text="文件传输 · TailRemote";
        BackColor=Color.FromArgb(241,245,251); ForeColor=ink;
        PositionWindow();
        page.Dock=DockStyle.Fill; page.Padding=new Padding(Px(12));
        page.ColumnStyles.Add(new ColumnStyle(SizeType.Percent,50));
        page.ColumnStyles.Add(new ColumnStyle(SizeType.Percent,50));
        page.RowStyles.Add(new RowStyle(SizeType.Absolute,Px(42)));
        page.RowStyles.Add(new RowStyle(SizeType.Percent,100));
        page.RowStyles.Add(new RowStyle(SizeType.Absolute,Px(42)));
        page.RowStyles.Add(new RowStyle(SizeType.Absolute,0));
        Controls.Add(page);
        var top=Bar();
        var title=LabelFor("文件传输",true);
        title.Font=new Font(Font.FontFamily,14,FontStyle.Bold);
        top.Controls.Add(title);
        status.Dock=DockStyle.Fill; status.TextAlign=ContentAlignment.MiddleRight;
        status.AutoEllipsis=true; top.Controls.Add(status);
        top.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
        top.ColumnStyles.Add(new ColumnStyle(SizeType.Percent,100));
        Span(top,0);
        string device=new Uri(url).Host.Split('.')[0];
        left=BuildPane(true,"主控机   ·   本机");
        right=BuildPane(false,"被控机   ·   "+device);
        var tools=Bar();
        tools.ColumnStyles.Add(new ColumnStyle(SizeType.Percent,100));
        queueTitle.Dock=DockStyle.Fill; queueTitle.TextAlign=ContentAlignment.MiddleLeft;
        queueTitle.Font=new Font(Font,FontStyle.Bold); tools.Controls.Add(queueTitle);
        foreach(string label in new[]{"暂停","继续","取消","清除已完成"}) {
            var b=Btn(label,()=>Operate(label));
            tools.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
            tools.Controls.Add(b);
        }
        Span(tools,2);
        SetupList(queue,new[]{"文件名","进度 / 速度","大小","发送位置","接收位置","状态"},new[]{19,17,10,21,21,12});
        queue.ShowItemToolTips=true;
        Span(queue,3);
        UpdateQueue();
        Resize+=(s,e)=>AdjustQueue();
        ticker.Tick+=(s,e)=>TickRows();
        ticker.Start();
        Shown+=async (s,e)=>{
            PositionWindow();
            await Task.WhenAll(Init(left,"桌面"),Init(right,"下载"));
        };
        FormClosing+=OnClosing;
        FormClosed+=(s,e)=>ticker.Dispose();
    }
    void Span(Control c,int row) { page.Controls.Add(c,0,row); page.SetColumnSpan(c,2); }
    TableLayoutPanel Bar() {
        return new TableLayoutPanel {Dock=DockStyle.Fill,Margin=Padding.Empty,GrowStyle=TableLayoutPanelGrowStyle.AddColumns,RowCount=1};
    }
    Label LabelFor(string text,bool bold) {
        return new Label {Text=text,AutoSize=true,Anchor=AnchorStyles.Left,UseMnemonic=false,
            Font=bold?new Font(Font,FontStyle.Bold):Font};
    }
    Button Btn(string label,Action run,bool primary=false) {
        var b=new Button {Text=label,AutoSize=true,AutoSizeMode=AutoSizeMode.GrowAndShrink,FlatStyle=FlatStyle.Flat,
            Padding=new Padding(Px(5),0,Px(5),0),BackColor=primary?blue:Color.White,ForeColor=primary?Color.White:blue,
            Anchor=AnchorStyles.Left,Margin=new Padding(Px(3),0,Px(3),0),UseMnemonic=false};
        b.FlatAppearance.BorderSize=0;
        b.Click+=(s,e)=>run();
        return b;
    }
    void SetupList(ListView view,string[] names,int[] widths) {
        view.Dock=DockStyle.Fill; view.View=View.Details; view.FullRowSelect=true;
        view.HideSelection=false; view.BorderStyle=BorderStyle.None;
        view.HeaderStyle=ColumnHeaderStyle.Nonclickable; view.ForeColor=ink;
        foreach(var name in names) view.Columns.Add(name);
        view.Resize+=(s,e)=>{
            int w=Math.Max(1,view.ClientSize.Width-SystemInformation.VerticalScrollBarWidth-4);
            for(int i=0;i<widths.Length;i++) view.Columns[i].Width=w*widths[i]/100;
        };
        view.KeyDown+=(s,e)=>{
            if(e.Control && e.KeyCode==Keys.A) {
                view.BeginUpdate();
                foreach(ListViewItem item in view.Items) item.Selected=true;
                view.EndUpdate(); e.SuppressKeyPress=true;
            }
        };
    }
    sealed class Pane {
        public bool local,busy;
        public int revision;
        public string path="";
        public Button send,up,create;
        public TextBox address=new TextBox();
        public ListView items=new ListView();
        public FlowLayoutPanel places=new FlowLayoutPanel();
        public Label count=new Label();
    }
    Pane BuildPane(bool local,string title) {
        var p=new Pane {local=local};
        var box=new TableLayoutPanel {Dock=DockStyle.Fill,BackColor=Color.White,Padding=new Padding(Px(9)),ColumnCount=1};
        box.ColumnStyles.Add(new ColumnStyle(SizeType.Percent,100));
        foreach(int h in new[]{40,36,38,0,26})
            box.RowStyles.Add(new RowStyle(h==0?SizeType.Percent:SizeType.Absolute,h==0?100:Px(h)));
        page.Controls.Add(box,local?0:1,1);
        var header=Bar();
        header.ColumnStyles.Add(new ColumnStyle(SizeType.Percent,100));
        header.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
        var label=LabelFor(title,true);
        label.ForeColor=local?blue:Color.Teal;
        header.Controls.Add(label);
        p.send=Btn(local?"发送  →":"←  发送",()=>Send(p),true);
        p.send.Enabled=false;
        header.Controls.Add(p.send); box.Controls.Add(header);
        var nav=Bar();
        foreach(int width in new[]{0,0,100,0}) nav.ColumnStyles.Add(new ColumnStyle(width==0?SizeType.AutoSize:SizeType.Percent,width));
        p.up=Btn("↑",()=>Up(p)); nav.Controls.Add(p.up);
        nav.Controls.Add(Btn("刷新",()=>Navigate(p,p.path)));
        p.address.Anchor=AnchorStyles.Left|AnchorStyles.Right;
        p.address.KeyDown+=(s,e)=>{if(e.KeyCode==Keys.Enter){ e.SuppressKeyPress=true; Navigate(p,p.address.Text); }};
        nav.Controls.Add(p.address);
        p.create=Btn("新建文件夹",()=>NewFolder(p)); nav.Controls.Add(p.create);
        p.up.Enabled=p.create.Enabled=false;
        box.Controls.Add(nav);
        p.places.Dock=DockStyle.Fill; p.places.WrapContents=false; p.places.AutoScroll=true;
        box.Controls.Add(p.places);
        SetupList(p.items,new[]{"名称","修改时间","大小"},new[]{55,27,18});
        p.items.SmallImageList=Icons();
        p.items.ItemActivate+=(s,e)=>{
            if(p.items.SelectedItems.Count!=1) return;
            var f=(Entry)p.items.SelectedItems[0].Tag;
            if(f.dir) Navigate(p,f.path??FileClient.Child(p.path,f.name));
        };
        p.items.KeyDown+=(s,e)=>{ if(e.KeyCode==Keys.Back) Up(p); };
        p.items.SelectedIndexChanged+=(s,e)=>{if(left!=null && right!=null) UpdateSelection();};
        box.Controls.Add(p.items);
        p.count.Dock=DockStyle.Fill; p.count.TextAlign=ContentAlignment.MiddleLeft;
        box.Controls.Add(p.count);
        return p;
    }
    ImageList Icons() {
        int d=Px(24);
        var images=new ImageList {ImageSize=new Size(d,d),ColorDepth=ColorDepth.Depth32Bit};
        for(int i=0;i<2;i++) {
            var bmp=new Bitmap(d,d);
            using(var g=Graphics.FromImage(bmp)) {
                g.ScaleTransform(scale,scale);
                if(i==0) {
                    g.FillRectangle(Brushes.Goldenrod,2,5,9,6);
                    g.FillRectangle(Brushes.Goldenrod,2,7,19,12);
                    g.FillRectangle(Brushes.SandyBrown,2,9,19,10);
                } else {
                    g.FillRectangle(Brushes.AliceBlue,5,3,13,17);
                    g.DrawRectangle(Pens.SteelBlue,5,3,13,17);
                    g.DrawLine(Pens.SteelBlue,8,9,15,9);
                    g.DrawLine(Pens.SteelBlue,8,13,15,13);
                }
            }
            images.Images.Add(bmp);
        }
        return images;
    }
    void UpdateSelection() {
        bool valid=left.path!="" && right.path!="" && !left.busy && !right.busy;
        foreach(var p in new[]{left,right}) {
            int n=p.items.SelectedItems.Count;
            p.send.Enabled=valid && n>0;
            p.up.Enabled=p.create.Enabled=p.path!="" && !p.busy;
            p.count.Text=p.busy?"正在读取…":p.items.Items.Count+" 项    ·    已选 "+n;
        }
    }
    void Notice(string text,bool error=false) {
        status.ForeColor=error?Color.Firebrick:Color.Teal; status.Text=text;
    }
    Task Init(Pane p,string start) { return LoadPath(p,"",start); }
    async void Navigate(Pane p,string path) { await LoadPath(p,path,null); }
    async Task LoadPath(Pane p,string path,string start) {
        int rev=++p.revision;
        p.busy=true; UpdateSelection();
        try {
            path=FileClient.DirectoryPath(path);
            var entries=await Task.Run(()=>client.List(p.local,path));
            if(rev!=p.revision || closing) return;
            if(path=="") {
                p.places.Controls.Clear();
                p.places.Controls.Add(Btn("此电脑",()=>Navigate(p,"")));
                foreach(var f in entries) p.places.Controls.Add(Btn(f.name,()=>Navigate(p,f.path)));
                if(!p.local) Notice("已连接  ·  双击目录进入，选中文件或文件夹后发送");
                var initial=entries.FirstOrDefault(x=>x.name==start);
                if(initial!=null) { await LoadPath(p,initial.path,null); return; }
            }
            var rows=entries.OrderByDescending(f=>f.dir).ThenBy(f=>f.name).Select(f=>{
                var modified=f.modified>0?DateTimeOffset.FromUnixTimeMilliseconds(f.modified).ToLocalTime().ToString("yyyy-MM-dd HH:mm"):"";
                return new ListViewItem(new[]{f.name,modified,f.dir?"文件夹":SizeText(f.size)},f.dir?0:1){Tag=f};
            }).ToArray();
            if(!p.local) Notice("已连接  ·  双击目录进入，选中文件或文件夹后发送");
            p.path=path;
            p.items.BeginUpdate(); p.items.Items.Clear(); p.items.Items.AddRange(rows); p.items.EndUpdate();
        } catch(Exception ex) { if(rev==p.revision) Notice(ex.Message,true); }
        finally {
            if(rev==p.revision && !closing) {
                p.busy=false; p.address.Text=p.path==""?"此电脑":p.path; UpdateSelection();
            }
        }
    }

    void Up(Pane p) {
        if(p.path=="" || p.busy) return;
        Navigate(p,Path.GetDirectoryName(p.path)??"");
    }
    async void NewFolder(Pane p) {
        using(var dlg=new Form {Text="新建文件夹",StartPosition=FormStartPosition.CenterParent,FormBorderStyle=FormBorderStyle.FixedDialog,
            ClientSize=new Size(Px(360),Px(95)),Font=Font,MaximizeBox=false,MinimizeBox=false}) {
            var input=new TextBox {Left=Px(14),Top=Px(12),Width=Px(332)};
            var ok=new Button {Text="创建",DialogResult=DialogResult.OK,Left=Px(255),Top=Px(50),Width=Px(90),Height=Px(30)};
            dlg.Controls.AddRange(new Control[]{input,ok}); dlg.AcceptButton=ok;
            if(dlg.ShowDialog(this)!=DialogResult.OK) return;
            string parent=p.path,name=input.Text;
            try { await Task.Run(()=>client.Mkdir(p.local,parent,name,false)); if(p.path==parent) Navigate(p,parent); }
            catch(Exception ex) { Notice(ex.Message,true); }
        }
    }
    sealed class TransferRow {
        public Job job;
        public ListViewItem row;
        public CancellationTokenSource running;
        public bool paused,cancel;
        public long last;
        public DateTime time;
    }
    async void Send(Pane source) {
        var selected=source.items.SelectedItems.Cast<ListViewItem>().Select(x=>(Entry)x.Tag).ToArray();
        source.items.SelectedItems.Clear();
        planning++;
        try { await Plan(selected,source.local,source.path,source.local?right.path:left.path,0); }
        catch(Exception ex) { Notice(ex.Message,true); }
        finally { planning--; Pump(); RefreshPanes(); }
    }
    async Task Plan(Entry[] entries,bool upload,string from,string to,int depth) {
        if(closing) return;
        if(depth>128) throw new IOException("目录层级过深");
        foreach(var file in entries) {
            if(closing) return;
            if(file.dir) {
                string sub=FileClient.Child(from,file.name);
                var children=await Task.Run(()=>client.List(upload,sub));
                if(closing) return;
                var target=await Task.Run(()=>client.Mkdir(!upload,to,file.name,true));
                await Plan(children,upload,sub,target,depth+1);
            } else {
                var row=new ListViewItem(new[]{file.name,"—",SizeText(file.size),from,to,"等待"});
                var item=new TransferRow {job=new Job {from=from,to=to,file=file,upload=upload},row=row};
                tasks.Add(item); queue.Items.Add(row);
            }
        }
    }
    void AdjustQueue() {
        page.RowStyles[3].Height=tasks.Count==0?0:Math.Min(ClientSize.Height*.26f,Px(210));
    }
    void UpdateQueue() {
        queueTitle.Text="传输队列   "+tasks.Count+"    ·    "+(tasks.Count==0?"暂无任务":"选中任务操作，未选中时操作全部");
        AdjustQueue();
    }
    void TickRows() {
        foreach(var t in tasks.Where(t=>t.running!=null)) {
            long n=Interlocked.Read(ref t.job.done);
            var now=DateTime.UtcNow;
            double seconds=Math.Max(.001,(now-t.time).TotalSeconds);
            t.row.SubItems[1].Text=(100.0*n/Math.Max(1,t.job.file.size)).ToString("0.0")+"%  "+SizeText((long)(Math.Max(0,n-t.last)/seconds))+"/s";
            t.last=n;t.time=now;
        }
    }
    void Operate(string op) {
        bool all=queue.SelectedItems.Count==0;
        foreach(var t in tasks.ToArray()) {
            if(op=="清除已完成") {
                if(t.running==null && (t.job.complete || t.cancel)) {tasks.Remove(t);queue.Items.Remove(t.row);}
                continue;
            }
            if(t.job.complete || t.cancel || (!all && !t.row.Selected)) continue;
            if(op=="继续") {t.paused=false; continue;}
            t.paused=true; t.cancel=op=="取消";
            if(t.running!=null) t.running.Cancel();
            else if(t.cancel) CancelPending(t);
            t.row.SubItems[5].Text=t.cancel?"已取消":"已暂停";
        }
        Pump();
    }
    async void CancelPending(TransferRow t) {
        t.running=new CancellationTokenSource();
        await Task.Run(()=>Cleanup(t));
        t.running.Dispose(); t.running=null;
        Pump();
    }
    void Cleanup(TransferRow t) {
        try { client.Discard(t.job); } catch(Exception) { System.Diagnostics.Trace.WriteLine("临时文件清理失败"); }
    }
    void Pump() {
        if(closing) return;
        UpdateQueue();
        int slots=2-tasks.Count(t=>t.running!=null);
        foreach(var t in tasks.Where(t=>!t.paused && !t.job.complete && t.running==null).Take(slots).ToArray()) Run(t);
    }
    void RefreshPanes() {
        if(closing || planning>0 || tasks.Any(x=>x.running!=null)) return;
        foreach(var p in new[]{left,right}) if(!p.busy) Navigate(p,p.path);
    }
    async void Run(TransferRow t) {
        var stop=t.running=new CancellationTokenSource();
        t.time=DateTime.UtcNow; t.last=t.job.done;
        t.row.SubItems[5].Text="传输中";
        try {
            await Task.Run(()=>client.Transfer(t.job,stop.Token));
            t.row.SubItems[1].Text="100%";
            t.row.SubItems[4].Text=t.job.output;
            t.row.SubItems[5].Text="已完成";
        } catch(Exception ex) {
            if(!stop.IsCancellationRequested) {
                t.paused=true;
                t.row.SubItems[5].Text="失败 · 可继续";
                t.row.ToolTipText=ex.Message; Notice(ex.Message,true);
            }
        }
        if(t.cancel) await Task.Run(()=>Cleanup(t));
        stop.Dispose(); t.running=null;
        Pump(); RefreshPanes();
    }
    async void OnClosing(object sender,FormClosingEventArgs args) {
        if(closing) {args.Cancel=planning!=0 || tasks.Any(t=>t.running!=null);return;}
        if(planning==0 && tasks.All(t=>t.job.complete || t.cancel && t.running==null)) {closing=true;return;}
        args.Cancel=true;
        if(MessageBox.Show(this,"关闭会取消尚未完成的传输，确定关闭？","文件传输",MessageBoxButtons.OKCancel)!=DialogResult.OK) return;
        closing=true; Enabled=false;
        foreach(var t in tasks.Where(x=>!x.job.complete && !x.cancel)) {
            t.cancel=true;
            if(t.running!=null) t.running.Cancel();
            else CancelPending(t);
        }
        do {await Task.Delay(50);} while(planning!=0 || tasks.Any(t=>t.running!=null));
        Close();
    }
    [STAThread]
    static void Main(string[] args) {
        Application.EnableVisualStyles();
        Application.SetCompatibleTextRenderingDefault(false);
        ServicePointManager.DefaultConnectionLimit=8;
        ServicePointManager.SecurityProtocol=SecurityProtocolType.Tls12;
        Guid channel;
        if(args.Length==3 && args[1]=="--receive" && Guid.TryParseExact(args[2],"D",out channel)) {
            bool first;
            using(var instance=new Mutex(false,@"Local\TailRemote.Copy."+args[2],out first)) {
                if(first) using(var receiver=new CopyReceiver(args[0],args[2])) Application.Run(receiver);
            }
            return;
        }
        long hwnd;
        if(args.Length!=2 || !long.TryParse(args[1],out hwnd)) return;
        try { Application.Run(new FileWindow(args[0],new IntPtr(hwnd))); }
        catch(Exception ex) { MessageBox.Show(ex.Message,"文件传输"); }
    }
}
