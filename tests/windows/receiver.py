"""Run the real WinForms receiver against a mock endpoint with a test file-drop sink."""
from pathlib import Path
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import tempfile, os, subprocess, threading, uuid, json

channel = str(uuid.uuid4())
states = []
class Handler(BaseHTTPRequestHandler):
    def do_POST(self):
        path = self.path.split('?')[0]
        if path == '/api/files/copied':
            assert self.headers['X-Copy-Channel']==channel
            state = self.headers.get('X-Copy-State')
            entries = [] if states else [
                dict(path='C:\\Example',name='测试.txt',dir=False,size=5),
                dict(path='C:\\Example',name='资料',dir=True,size=0)]
            states.append(state)
            data=json.dumps(dict(entries=entries)).encode()
        elif path == '/api/files/list':
            data=b'{"entries":[{"name":"sub.txt","dir":false,"size":5}]}'
        else:
            assert path == '/api/files/read'
            data=b'hello'
        self.send_response(200)
        self.send_header('Content-Length',str(len(data)))
        self.end_headers()
        self.wfile.write(data)
    def log_message(self, *args): pass

with tempfile.TemporaryDirectory() as tmp, ThreadingHTTPServer(('127.0.0.1',0),Handler) as server:
    exe = Path(tmp)/'receiver.exe'
    compiler=Path(os.environ['WINDIR'])/'Microsoft.NET/Framework64/v4.0.30319/csc.exe'
    subprocess.run([str(compiler),'/nologo','/nowarn:0649','/codepage:65001','/r:System.Web.Extensions.dll','/platform:x64',
                    '/out:'+str(exe),'panel\\FileClient.cs','panel\\CopyReceiver.cs','tests\\test_copy_receiver.cs'],
                   cwd=Path(__file__).resolve().parents[2]/'windows',check=True)
    threading.Thread(target=server.serve_forever,daemon=True).start()
    result=subprocess.run([str(exe),'http://127.0.0.1:'+str(server.server_port),channel],
                          env=dict(os.environ,TEMP=tmp,TMP=tmp),timeout=16)
    server.shutdown()
    print('receiver result',result.returncode,'states',states)
    assert result.returncode==0 and 'ready' in states
