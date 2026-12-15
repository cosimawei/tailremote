import os, subprocess, tempfile, sys
from pathlib import Path

root = Path(__file__).resolve().parents[2]
build = Path(sys.argv[1]).resolve()
csc = Path(os.environ["WINDIR"])/"Microsoft.NET/Framework64/v4.0.30319/csc.exe"
with tempfile.TemporaryDirectory() as temp:
    tmp = Path(temp)
    exe = tmp/"test.exe"
    subprocess.run([str(csc),"/nologo","/codepage:65001","/main:TestFiles","/platform:x64",
                    "/r:System.Web.Extensions.dll","/out:"+str(exe),
                    "panel\\FileWindow.cs","panel\\FileClient.cs","panel\\CopyReceiver.cs","tests\\test_file_client.cs"],
                   cwd=root/"windows",check=True)
    (tmp/"local").mkdir()
    (tmp/"remote").mkdir()
    with subprocess.Popen([str(build/"tailremote-http-test.exe"),str(root/"web"),str(tmp/"remote")],
                          stdin=subprocess.PIPE,stdout=subprocess.PIPE,text=True) as host:
        try:
            port = int(host.stdout.readline())
            subprocess.run([str(exe),f"http://127.0.0.1:{port}",str(tmp/"local"),str(build/"layout.png")],
                           check=True,timeout=60)
        finally:
            host.communicate("stop\n",timeout=12)
