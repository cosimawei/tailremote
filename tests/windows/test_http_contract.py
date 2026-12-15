"""Raw TCP tests of production Windows routes; no HTTP client/server library.
"""
import concurrent.futures
import hashlib
import json
import os
import queue
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from urllib.parse import quote

EXE = Path(os.environ['LOCALAPPDATA']) / 'TailRemoteBuild-tailrtc/build-x64/Release/tailremote-http-test.exe'
if '--host' in sys.argv:
    i = sys.argv.index('--host')
    EXE = Path(sys.argv[i + 1]); del sys.argv[i:i + 2]

def payload(n):
    return (bytes(range(256)) * ((n + 255) // 256))[:n]

class Wire:
    def __init__(self, port):
        self.sock = socket.create_connection(('127.0.0.1', port), timeout=5)
        self.sock.settimeout(5)
        self.buf = b''
    def __enter__(self): return self
    def __exit__(self, *args): self.close()
    def close(self, reset=False):
        if reset: self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('HH', 1, 0))
        self.sock.close()
    def send(self, data): self.sock.sendall(data.encode() if isinstance(data, str) else data)
    def read(self, n):
        while len(self.buf) < n:
            data = self.sock.recv(max(65536, n - len(self.buf)))
            if not data: raise EOFError('connection closed')
            self.buf += data
        out, self.buf = self.buf[:n], self.buf[n:]
        return out
    def line(self):
        while b'\r\n' not in self.buf: self.buf += self.read_more()
        line, self.buf = self.buf.split(b'\r\n', 1)
        return line
    def read_more(self):
        data = self.sock.recv(65536)
        if not data: raise EOFError('connection closed')
        return data
    def response(self, head=False):
        status = int(self.line().split()[1]); headers = {}
        while True:
            line = self.line()
            if not line: break
            k, v = line.split(b':', 1); headers[k.decode().lower()] = v.strip().decode('utf-8')
        body = b''
        if not head and status >= 200 and status not in (204, 304):
            if headers.get('transfer-encoding') == 'chunked':
                while True:
                    n = int(self.line().split(b';')[0], 16)
                    if not n:
                        assert self.line() == b''; break
                    body += self.read(n); assert self.read(2) == b'\r\n'
            else: body = self.read(int(headers.get('content-length', 0)))
        return status, headers, body

def unused_port():
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0)); return s.getsockname()[1]

class HTTPContract(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='tailremote-http-')
        self.root = Path(self.tmp.name); self.web = self.root / 'Web'; self.web.mkdir()
        self.files = self.root / 'files'; self.files.mkdir()
        self.index = b'<!doctype html><title>HTTP contract fixture</title>'
        (self.web / 'index.html').write_bytes(self.index)
        (self.root / 'private.txt').write_bytes(b'private parent resource')
        for name in ['app.js', 'style.css', 'image.webp', 'icon.png', 'icon.svg', 'app.webmanifest']:
            (self.web / name).write_bytes(('fixture:' + name).encode())
        self.log = open(self.root / 'host.log', 'w')
        self.proc = subprocess.Popen([str(EXE), str(self.web), str(self.files)], stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE, stderr=self.log, text=True)
        self.addCleanup(self.stop_host)
        ready = queue.Queue()
        threading.Thread(target=lambda: ready.put(self.proc.stdout.readline()), daemon=True).start()
        self.port = int(ready.get(timeout=15).strip())
        self.origin = f'http://127.0.0.1:{self.port}'
        self.wait(lambda: self.request()[0] == 200)
    def stop_host(self):
        try:
            try:
                self.proc.stdin.write('stop\n'); self.proc.stdin.flush()
            except OSError:
                pass
            try:
                self.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.proc.kill(); self.proc.wait(); self.fail('isolated fixture did not stop')
        finally:
            for h in (self.proc.stdin, self.proc.stdout, self.log):
                try: h.close()
                except OSError: pass
            self.tmp.cleanup()
        self.assertEqual(self.proc.returncode, 0)
    def wait(self, predicate):
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            if predicate(): return
            time.sleep(.01)
        self.fail('condition did not become true within 5 seconds')
    def header(self, path='/', method='GET', headers=None, body=b'', port=None):
        p = port or self.port
        h = {'Host': f'127.0.0.1:{p}'}; h.update(headers or {})
        lower = {k.lower() for k in h}
        if 'content-length' not in lower and 'transfer-encoding' not in lower: h['Content-Length'] = str(len(body))
        return (f'{method} {path} HTTP/1.1\r\n' + ''.join(f'{k}: {v}\r\n' for k, v in h.items()) + '\r\n').encode()
    def request(self, path='/', method='GET', headers=None, body=b'', port=None):
        with Wire(port or self.port) as c:
            c.send(self.header(path, method, headers, body, port)); c.send(body)
            return c.response(head=method == 'HEAD')
    def post(self, path, body=b'{}', **kw):
        h = {'Origin': self.origin}; h.update(kw.pop('headers', {}))
        return self.request(path, 'POST', h, body, **kw)
    def direct(self, port=None, **fields):
        fields.setdefault('enabled', True)
        if port: fields['port'] = port
        result = self.post('/api/direct', json.dumps(fields).encode())
        self.assertEqual(result[0], 200, result)
        return json.loads(result[2])
    def enable(self):
        p = unused_port(); cfg = self.direct(p)
        self.wait(lambda: self.request(port=p)[0] == 200)
        return p, cfg['token']
    def upload(self, name, body, chunked=False, **kw):
        h = {'Origin': self.origin, 'X-Filename': name}; h.update(kw.pop('headers', {}))
        if chunked:
            h['Transfer-Encoding'] = 'chunked'
            body = b''.join(f'{len(b):x}\r\n'.encode() + b + b'\r\n' for b in body) + b'0\r\n\r\n'
        r = self.request('/api/files/upload', 'POST', h, body, **kw)
        self.assertEqual(r[0], 200, r)
        return json.loads(r[2])
    def test_fragmented_headers_sequential_keepalive(self):
        with Wire(self.port) as c:
            for b in self.header(): c.send(bytes([b]))
            self.assertEqual(c.response()[2], self.index)
            for path, method in [('/style.css', 'HEAD'), ('/app.js', 'GET'), ('/api/device', 'GET')]:
                c.send(self.header(path, method)); r = c.response(head=method == 'HEAD')
                self.assertEqual(r[0], 200)
                if method == 'HEAD': self.assertEqual(r[2], b'')
    def test_shutdown_with_idle_keepalive(self):
        with Wire(self.port) as c:
            c.send(self.header())
            self.assertEqual(c.response()[0], 200)
            self.proc.stdin.write('stop\n')
            self.proc.stdin.flush()
            self.assertEqual(self.proc.wait(timeout=4), 0)
    def test_expect_continue(self):
        b = payload(65536)
        with Wire(self.port) as c:
            c.send(self.header('/api/files/upload', 'POST', {'Origin': self.origin, 'X-Filename': 'expect.bin', 'Expect': '100-continue'}, b))
            self.assertEqual(c.response()[0], 100)
            c.send(b); self.assertEqual(c.response()[0], 200)
        self.assertEqual((self.files / 'expect.bin').read_bytes(), b)
    def test_chunked_single_multiple_empty(self):
        for chunks in [[b'hello'], [b'one', b'two', b'three'], []]:
            with self.subTest(chunks=len(chunks)):
                name = f'chunk-{len(chunks)}.bin'; r = self.upload(name, chunks, True)
                self.assertEqual(r['size'], len(b''.join(chunks)))
                self.assertEqual((self.files / name).read_bytes(), b''.join(chunks))
    def test_large_content_length_upload(self):
        b = payload(8 * 1024 * 1024 + 73); r = self.upload('large.bin', b)
        self.assertEqual(r['size'], len(b)); self.assertEqual(hashlib.sha256((self.files / 'large.bin').read_bytes()).digest(), hashlib.sha256(b).digest())
    def test_large_chunked_upload(self):
        b = payload(8 * 1024 * 1024 + 37); r = self.upload('large.bin', [b[i:i+65536] for i in range(0, len(b), 65536)], True)
        self.assertEqual(r['size'], len(b)); self.assertEqual((self.files / 'large.bin').read_bytes(), b)
    def test_lowercase_headers_filename_destination(self):
        b = b'lowercase headers'
        r = self.request('/api/files/upload', 'POST', {'origin': self.origin, 'x-filename': 'lower.bin', 'x-destination': 'Downloads'}, b)
        self.assertEqual(r[0], 200); self.assertEqual(json.loads(r[2]), {'name': 'lower.bin', 'path': 'lower.bin', 'destination': 'downloads', 'size': len(b)})
        self.assertEqual((self.files / 'lower.bin').read_bytes(), b)
    def test_malformed_chunk_cleanup(self):
        with Wire(self.port) as c:
            c.send(self.header('/api/files/upload', 'POST', {'Origin': self.origin, 'X-Filename': 'bad.bin', 'Transfer-Encoding': 'chunked'}))
            c.send(b'3\r\nabc\r\ninvalid\r\n')
            r = c.response(); self.assertEqual(r[0], 500)
            self.assertEqual(json.loads(r[2])["error"], "File upload failed")
        self.wait(lambda: not (self.files / 'bad.bin').exists()); self.assertEqual(self.request()[0], 200)
    def interrupted(self, chunked=False, reset=False):
        name = 'partial.bin'; file = self.files / name; c = Wire(self.port)
        h = {'Origin': self.origin, 'X-Filename': name}
        h.update({'Transfer-Encoding': 'chunked'} if chunked else {'Content-Length': str(8*1024*1024)})
        c.send(self.header('/api/files/upload', 'POST', h))
        c.send((b'10000\r\n' if chunked else b'') + payload(65536) + (b'\r\n' if chunked else b''))
        self.wait(lambda: file.exists() and file.stat().st_size > 0)
        c.close(reset); self.wait(lambda: not file.exists())
        self.assertEqual(self.request()[0], 200)
    def test_disconnect_fin_cleanup(self): self.interrupted()
    def test_disconnect_reset_cleanup(self): self.interrupted(reset=True)
    def test_chunked_premature_eof_cleanup(self): self.interrupted(chunked=True)
    def test_stream_clipboard_and_drop_paths(self):
        part = '/api/files/part'
        data = payload(2 * 1024 * 1024 + 11)
        headers = {'X-Filename': quote('资料.bin'), 'X-Total': str(len(data)), 'X-Upload-Id': 'c' * 32,
                   'X-Transfer-Id': 'tr-paste', 'X-Destination': 'clipboard', 'X-Offset': '0'}
        self.assertEqual(self.post(part, data[:500], headers=headers)[0], 200)
        headers['X-Offset'] = '500'
        wrong = {**headers, 'X-Destination': 'desktop'}
        self.assertEqual(self.post(part, data[500:600], headers=wrong)[0], 409)
        result = self.post(part, data[500:], headers=headers)
        self.assertEqual(json.loads(result[2])['path'], 'tr-paste/资料.bin')
        self.assertEqual((self.files / 'tr-paste' / '资料.bin').read_bytes(), data)
        drop = {**headers, 'X-Offset': '0', 'X-Upload-Id': 'd' * 32, 'X-Destination': 'desktop',
                'X-Relative-Path': quote('拖放/子目录/资料.bin')}
        self.assertEqual(self.post(part, data, headers=drop)[0], 200)
        self.assertEqual((self.files / '拖放' / '子目录' / '资料.bin').read_bytes(), data)

    def test_file_manager_isolated_transfer(self):
        path = quote(str(self.files))
        folder = self.files / '中文 + 资料'
        directory = quote(str(folder))
        create = '/api/files/mkdir?path=' + path + '&name=' + quote(folder.name)
        self.assertEqual(self.post(create)[0], 200)
        self.assertEqual(self.post(create)[0], 409)
        self.assertEqual(self.post('/api/files/list?path='+quote(str(self.root)))[0], 403)
        self.assertEqual(self.post('/api/files/list?path='+directory)[0], 200)
        data = payload(3 * 1024 * 1024 + 9)
        headers = {'X-Upload-Id':'e'*32, 'X-Filename':quote('测试.bin'), 'X-Total':str(len(data)),
                   'X-Directory':directory, 'X-Offset':'0', 'Origin':self.origin}
        url = '/api/files/part'
        split = 800001
        with Wire(self.port) as c:
            c.send(self.header(url, 'POST', headers, data))
            c.send(data[:split])
            c.sock.shutdown(socket.SHUT_WR)
            self.assertEqual(c.response()[0], 400)
        query = self.post(url, b'', headers={**headers, 'X-Query':'1'})
        self.assertEqual(json.loads(query[2])['offset'], split)
        self.assertEqual(self.post(url, data[split:], headers={**headers, 'X-Offset':str(split)})[0], 200)
        self.assertEqual((folder / '测试.bin').read_bytes(), data)
        listing = json.loads(self.post('/api/files/list?path='+directory)[2])
        self.assertEqual(listing['entries'][0]['size'], len(data))
        read = '/api/files/read?path=' + directory + '&name=' + quote('测试.bin')
        self.assertEqual(self.post(read, b'', headers={'Range':'bytes=800001-'})[2], data[split:])
        empty = {**headers, 'X-Upload-Id':'f'*32, 'X-Total':'0'}
        self.assertEqual(self.post(url, b'', headers=empty)[0], 200)
        self.assertEqual((folder / '测试 (1).bin').read_bytes(), b'')
        self.assertEqual(json.loads(self.request('/api/status')[2])['connections'], 0)

    def test_resume_parts(self):
        path = '/api/files/part'
        data = payload(512 * 1024 + 81)
        headers = {'X-Upload-Id': 'a' * 32, 'X-Filename': quote('续传.bin'), 'X-Total': str(len(data))}
        def part(start, body):
            return self.post(path, body, headers={**headers, 'X-Offset': str(start)})
        split = 512 * 1024
        self.assertEqual(part(split, data[split:])[0], 410)
        for _ in range(2):
            response = part(0, data[:split])
            self.assertEqual(response[0], 200, response[2])
            self.assertEqual(json.loads(response[2])['offset'], split)
        self.assertEqual(part(split + 1, data[split+1:])[0], 409)
        for _ in range(2):
            response = part(split, data[split:])
            self.assertEqual(response[0], 200, response[2])
            self.assertEqual(json.loads(response[2])['offset'], len(data))
        self.assertEqual((self.files / '续传.bin').read_bytes(), data)
        self.assertEqual(len(list(self.files.glob('续传*.bin'))), 1)
        headers['X-Upload-Id'] = 'b' * 32
        self.assertEqual(part(0, data[:30])[0], 200)
        self.assertEqual(self.post(path, b'', headers={**headers, 'X-Cancel': '1'})[0], 200)
        self.assertEqual(len(list(self.files.glob('续传*.bin'))), 1)

    def test_download_ranges(self):
        path = '/api/files/download?token=known'
        data = payload(12345)
        (self.files / '文件 café.png').write_bytes(data)
        tag = self.request(path, 'HEAD')[1]['etag']
        for spec, expected in [('10-', data[10:]), ('11-42', data[11:43]), ('-5', data[-5:])]:
            status, headers, body = self.request(path, headers={'Range': 'bytes='+spec, 'If-Range': tag})
            self.assertEqual(status, 206)
            self.assertEqual(body, expected)
            self.assertEqual(headers['accept-ranges'], 'bytes')
        self.assertEqual(self.request(path, headers={'Range': 'bytes=12345-'})[0], 416)
        self.assertEqual(self.request(path, headers={'Range': 'bytes=5-', 'If-Range': 'old'})[2], data)

    def test_large_download_utf8_unknown_token(self):
        b = payload(8*1024*1024+97); (self.files / '文件 café.png').write_bytes(b)
        r = self.request('/api/files/download?token=known'); self.assertEqual(r[0], 200); self.assertEqual(r[2], b)
        self.assertEqual(r[1]['content-type'], 'application/octet-stream')
        self.assertEqual(r[1]['content-disposition'], 'attachment; filename="______ caf__.png"; filename*=UTF-8\'\'' + quote('文件 café.png'))
        for path in ['/api/files/download', '/api/files/download?token=unknown']:
            self.assertEqual(self.request(path)[0], 404)
    def test_empty_and_head_download_reuse(self):
        file = self.files / '文件 café.png'
        file.write_bytes(b'')
        with Wire(self.port) as c:
            c.send(self.header('/api/files/download?token=known', 'HEAD'))
            h = c.response(head=True)
            self.assertEqual(h[0], 200); self.assertEqual(h[2], b''); self.assertEqual(int(h[1]['content-length']), 0)
            self.assertIn('attachment;', h[1]['content-disposition'])
            c.send(self.header('/api/files/download?token=known', 'GET'))
            g = c.response()
            self.assertEqual(g[0], 200); self.assertEqual(g[2], b''); self.assertEqual(int(g[1]['content-length']), 0)
        def released():
            try: file.unlink(); return True
            except PermissionError: return False
        self.wait(released)
    def test_stalled_download_other_connections_and_release(self):
        file = self.files / '文件 café.png'
        with file.open('wb') as f: f.truncate(64*1024*1024)
        with Wire(self.port) as c:
            c.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024)
            c.send(self.header('/api/files/download?token=known'))
            self.assertEqual(c.response(head=True)[0], 200)
            start = time.monotonic(); self.assertEqual(self.request('/api/device')[0], 200)
            self.assertLess(time.monotonic() - start, 2)
        # Windows denies delete while the production ifstream is held.
        def released():
            try: file.unlink(); return True
            except PermissionError: return False
        self.wait(released)
    def test_static_mime_head_traversal(self):
        for path in ['/', '/display/1']:
            r = self.request(path); self.assertEqual(r[0], 200); self.assertEqual(r[2], self.index)
            self.assertEqual(r[1]['content-type'], 'text/html; charset=utf-8')
            self.assertEqual(r[1]['x-frame-options'], 'DENY'); self.assertEqual(r[1]['x-content-type-options'], 'nosniff')
        for file, mime in [('app.js', 'text/javascript'), ('style.css','text/css'), ('image.webp','image/webp'), ('icon.png','image/png'), ('icon.svg','image/svg+xml'), ('app.webmanifest','application/octet-stream')]:
            with self.subTest(file=file):
                r = self.request('/'+file); self.assertEqual(r[0], 200); self.assertEqual(r[1]['content-type'], mime)
                self.assertEqual(r[2], ('fixture:'+file).encode()); head=self.request('/'+file, 'HEAD'); self.assertEqual(head[0],200); self.assertEqual(head[2], b''); self.assertEqual(int(head[1]['content-length']),len(r[2]))
        for p in ['/../private.txt', '/%2e%2e/private.txt', '/sub/file.js', '/missing.js']:
            self.assertEqual(self.request(p)[0], 404)
    def test_loopback_security(self):
        for h in [{'Tailscale-Funnel-Request':'true'}, {'Host':'unknown.test'}, {'X-Forwarded-For':'100.64.0.9'}, {'Host':'unknown.test','X-Forwarded-For':'100.64.0.9'}]:
            self.assertEqual(self.request(headers=h)[0], 403)
        for path in ['/api/offer', '/api/files/upload']:
            for h in [{}, {'Origin':'http://attacker.test'}, {'Origin':self.origin.upper()}]:
                self.assertEqual(self.request(path, 'POST', h)[0], 403)
        with Wire(self.port) as c:
            c.send('GET / HTTP/1.1\r\n\r\n'); self.assertEqual(c.response()[0], 403)
    def test_unpaired_clipboard_files(self):
        self.assertEqual(self.post('/api/files/copied')[0],404)
        self.assertEqual(self.post('/api/files/copied',headers={'X-Copy-Channel':'a'*36})[0],404)
        self.assertEqual(self.post('/api/files/copied',headers={'Origin':'https://example.org'})[0],403)

    def test_custom_updates_disabled(self):
        for path in ('/api/update/check','/api/update/install'):
            self.assertEqual(self.post(path)[0],404)
        status = json.loads(self.request('/api/status')[2])
        self.assertTrue(status['update']['current'])
        self.assertEqual(status['update']['state'],'idle')

    def test_device_directory_scope(self):
        (self.web/'devices.html').write_bytes(b'device directory')
        self.assertEqual(self.request('/devices')[2], b'device directory')
        status, _, data = self.post('/api/devices')
        self.assertEqual(status, 200)
        self.assertEqual(json.loads(data), {'host':'', 'devices':[]})
        self.assertEqual(self.post('/api/devices', headers={'Origin':'https://example.org'})[0],403)
        self.assertEqual(self.post('/api/devices', headers={'X-Forwarded-For':'100.64.1.2'})[0],403)
        self.assertEqual(self.post('/api/devices/wake', b'{"dns":"unknown"}')[0],404)
        p, token = self.enable()
        headers = {'Origin':f'http://127.0.0.1:{p}', 'Cookie':'tr_direct='+token}
        self.assertEqual(self.request('/devices',port=p,headers=headers)[0],403)
        for route in ['/api/devices','/api/devices/wake']:
            self.assertEqual(self.post(route,port=p,headers=headers)[0],403)

    def test_direct_bootstrap_cookie_and_auth(self):
        p, token = self.enable(); origin = f'http://127.0.0.1:{p}'
        r = self.request('/?token='+token+'&other=value', port=p)
        self.assertEqual(r[0], 200); self.assertIn('text/html', r[1]['content-type'])
        for text in ['tr_direct='+token, 'HttpOnly', 'SameSite=Lax', 'Path=/']: self.assertIn(text,r[1]['set-cookie'])
        self.assertEqual(self.request('/api/status', port=p)[0],401)
        r = self.request('/api/status', headers={'Cookie':'other=a; tr_direct='+token,'X-Forwarded-For':'203.0.113.5'},port=p)
        self.assertEqual(r[0],200); self.assertFalse(json.loads(r[2])['localSettings'])
        for path in ['/api/direct','/api/settings','/api/peers']:
            self.assertEqual(self.request(path,port=p)[0],403)
            self.assertEqual(self.request(path,headers={'Cookie':'tr_direct='+token},port=p)[0],403)
        for path in ['/api/direct','/api/settings']:
            self.assertEqual(self.post(path,b'{}',headers={'Cookie':'tr_direct='+token,'Origin':origin},port=p)[0],403)
        self.assertEqual(self.request(headers={'Tailscale-Funnel-Request':'true'},port=p)[0],403)
        r = self.post('/api/auth',json.dumps({'token':token}).encode(),headers={'Origin':origin},port=p)
        self.assertEqual(r[0],200); self.assertIn('tr_direct='+token,r[1]['set-cookie'])
    def test_direct_file_auth_origin(self):
        p, token = self.enable(); cookie = {'Cookie':'tr_direct='+token}; origin=f'http://127.0.0.1:{p}'
        for path in ['/api/files/list', '/api/files/mkdir', '/api/files/read', '/api/files/part']:
            self.assertEqual(self.request(path, 'POST', {'Origin':origin}, port=p)[0], 401)
            self.assertEqual(self.request(path, 'POST', cookie, port=p)[0], 403)
        self.assertEqual(self.post('/api/files/list', headers=dict(cookie, Origin=origin), port=p)[0], 200)
        b=payload(32768); (self.files/'文件 café.png').write_bytes(b)
        for path, method in [('/api/files/upload','POST'),('/api/files/part','POST'),('/api/files/download?token=known','GET')]:
            r=self.request(path,method,{'Origin':origin},port=p); self.assertEqual(r[0],401); self.assertTrue(json.loads(r[2])['authRequired'])
        for h in [cookie,dict(cookie,Origin='http://wrong.test')]: self.assertEqual(self.request('/api/files/upload','POST',h,port=p)[0],403)
        self.upload('direct.bin',b,headers=dict(cookie,Origin=origin),port=p)
        self.assertEqual((self.files/'direct.bin').read_bytes(),b)
        self.assertEqual(self.request('/api/files/download?token=known',headers=cookie,port=p)[2],b)
    def test_direct_wrong_empty_rotated_cookie(self):
        p,token=self.enable()
        for t in ['wrong','']: self.assertEqual(self.request('/api/status',headers={'Cookie':'tr_direct='+t},port=p)[0],401)
        next_token=self.direct(p,rotateToken=True)['token']; self.assertNotEqual(token,next_token)
        self.assertEqual(self.request('/api/status',headers={'Cookie':'tr_direct='+token},port=p)[0],401)
        self.assertEqual(self.request('/api/status',headers={'Cookie':'tr_direct='+next_token},port=p)[0],200)
    def test_direct_rate_limit_peer_ip(self):
        p,token=self.enable()
        for i in range(6):
            r=self.post('/api/auth',b'{"token":"wrong"}',headers={'Origin':f'http://127.0.0.1:{p}','X-Forwarded-For':f'203.0.113.{i}'},port=p)
            self.assertEqual(r[0],401 if i<5 else 429); self.assertTrue(json.loads(r[2])['authRequired'])
    def test_direct_hot_swap_rollback_disable(self):
        p,token=self.enable(); q=unused_port(); self.direct(q)
        self.wait(lambda:self.request(port=q)[0]==200)
        with self.assertRaises(OSError): socket.create_connection(('127.0.0.1',p),timeout=1)
        with socket.socket() as held:
            held.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
            held.bind(('0.0.0.0',0)); held.listen(); occupied=held.getsockname()[1]
            r=self.post('/api/direct',json.dumps({'enabled':True,'port':occupied,'rotateToken':True}).encode()); self.assertEqual(r[0],500)
            self.assertEqual(self.request('/api/status',headers={'Cookie':'tr_direct='+token},port=q)[0],200)
        self.direct(enabled=False)
        with self.assertRaises(OSError): socket.create_connection(('127.0.0.1',q),timeout=1)
        self.assertEqual(self.request()[0],200)
    def test_api_body_limits(self):
        # /api/settings is forbidden in test mode after body parsing; no settings are written.
        for path,limit,accepted in [('/api/settings',512*1024,403),('/api/clipboard',4*1024*1024,400)]:
            r=self.post(path,b' '*limit); self.assertEqual(r[0],accepted)
            with Wire(self.port) as c:
                c.send(self.header(path,'POST',{'Origin':self.origin,'Content-Length':str(limit+1)}))
                self.assertEqual(c.response()[0],413)
    def test_chunked_api_and_malformed_auth_json(self):
        p,token=self.enable()
        for path,port,origin in [('/api/offer',self.port,self.origin),('/api/auth',p,f'http://127.0.0.1:{p}')]:
            self.assertEqual(self.request(path,'POST',{'Origin':origin,'Transfer-Encoding':'chunked'},b'2\r\n{}\r\n0\r\n\r\n',port)[0],411)
        self.assertEqual(self.post('/api/auth',b'{',headers={'Origin':f'http://127.0.0.1:{p}'},port=p)[0],400)
    def test_coalesced_keepalive(self):
        body = b'abc'
        upload = self.header('/api/files/upload', 'POST', {'Origin': self.origin}, body)
        with Wire(self.port) as c:
            c.send(self.header('/app.js') + upload + body + self.header('/api/device', headers={'Connection':'close'}))
            self.assertEqual(c.response()[2],b'fixture:app.js')
            r = c.response(); self.assertEqual(r[0],200); self.assertEqual(json.loads(r[2])['size'],3)
            self.assertEqual(c.response()[0],200)
            with self.assertRaises(EOFError): c.response()
    def assert_rejected(self, connection, status):
        actual, headers, _ = connection.response()
        self.assertEqual(actual, status)
        self.assertEqual(headers['connection'], 'close')
        self.assertEqual(connection.buf, b'')
        self.assertEqual(connection.sock.recv(1), b'')
    def test_rejected_post_unread_body(self):
        direct, _ = self.enable()
        for port, path, headers, status in [
            (direct, '/api/files/upload', {}, 401),
            (self.port, '/api/settings', {'Origin': self.origin, 'Content-Length': str(512*1024+1)}, 413),
            (self.port, '/api/offer', {}, 403),
        ]:
            with self.subTest(status=status), Wire(port) as c:
                c.send(self.header(path, 'POST', headers, b'abc', port) + b'abc' + self.header(port=port))
                self.assert_rejected(c, status)
    def test_expect_rejection_without_body(self):
        port, token = self.enable()
        for path, headers, status in [
            ('/api/files/upload', {}, 401),
            ('/api/files/upload', {'Cookie':'tr_direct='+token, 'Origin':'http://wrong.test'}, 403),
            ('/api/auth', {'Origin':f'http://127.0.0.1:{port}', 'Content-Length':str(512*1024+1)}, 413),
        ]:
            with self.subTest(status=status), Wire(port) as c:
                c.send(self.header(path, 'POST', dict(headers, Expect='100-continue'), b'abc', port))
                self.assert_rejected(c, status)
    def test_oversized_header(self):
        with Wire(self.port) as c:
            c.send(self.header(headers={'X-Large':'a'*65536}))
            self.assert_rejected(c, 431)
        self.assertEqual(self.request()[0],200)
    def test_unsupported_api_transfer_encoding(self):
        with Wire(self.port) as c:
            c.send(self.header('/api/offer','POST',{'Origin':self.origin,'Transfer-Encoding':'gzip'}))
            self.assert_rejected(c, 400)
    def test_invalid_content_length(self):
        for value in ['invalid','18446744073709551616','-1']:
            with self.subTest(value=value), Wire(self.port) as c:
                c.send(self.header('/api/settings','POST',{'Origin':self.origin,'Content-Length':value}))
                self.assert_rejected(c, 400)
    def test_transfer_encoding_with_content_length(self):
        with Wire(self.port) as c:
            h = self.header('/api/files/upload','POST',{'Origin':self.origin,'X-Filename':'tecl.bin',
                            'Transfer-Encoding':'chunked','Content-Length':'5'})
            c.send(h + b'0\r\n\r\n' + self.header())
            self.assert_rejected(c, 400)
            self.assertFalse((self.files/'tecl.bin').exists())
    def test_conflicting_duplicate_content_lengths(self):
        with Wire(self.port) as c:
            h = self.header('/api/files/upload','POST',{'Origin':self.origin,'X-Filename':'duplicate.bin','Content-Length':'3'})
            c.send(h[:-2] + b'Content-Length: 9\r\n\r\nabc' + self.header())
            self.assert_rejected(c, 400)
            self.assertFalse((self.files/'duplicate.bin').exists())
    def test_chunk_extensions_trailers_and_pipeline(self):
        with Wire(self.port) as c:
            h = self.header('/api/files/upload', 'POST', {'Origin':self.origin,'Transfer-Encoding':'chunked',
                            'X-Filename':'extended.bin'})
            c.send(h + b'3;name=value\r\nabc\r\n0\r\nX-Checksum: ok\r\n\r\n' + self.header())
            self.assertEqual(c.response()[0], 200)
            self.assertEqual(c.response()[2], self.index)
            self.assertEqual((self.files/'extended.bin').read_bytes(), b'abc')
    def test_direct_api_body_limit_and_origin(self):
        p,token=self.enable(); origin=f'http://127.0.0.1:{p}'
        for h in [{},{'Origin':'http://wrong.test'}]:
            self.assertEqual(self.request('/api/auth','POST',h,b'{}',p)[0],403)
        with Wire(p) as c:
            c.send(self.header('/api/auth','POST',{'Origin':origin,'Content-Length':str(512*1024+1),'Connection':'close'},port=p))
            self.assertEqual(c.response()[0],413)
        r=self.post('/api/auth',json.dumps({'token':token}).encode(),headers={'Origin':origin.upper()},port=p)
        self.assertEqual(r[0],200)
    def test_upload_filename_sanitization_and_exclusive_collision(self):
        self.upload('../leaf.bin',b'first')
        r=self.upload('leaf.bin',b'second')
        self.assertEqual(r['name'],'leaf (1).bin')
        self.assertEqual((self.files/'leaf.bin').read_bytes(),b'first')
        self.assertEqual((self.files/'leaf (1).bin').read_bytes(),b'second')
    def test_twenty_concurrent_mixed_requests(self):
        def run(i):
            if i%3==0: self.assertEqual(self.request('/style.css')[2],b'fixture:style.css')
            elif i%3==1: self.assertEqual(json.loads(self.request('/api/device')[2])['service'],'tailremote')
            else:
                b=payload(128*1024+i); self.upload(f'concurrent-{i}.bin',b); self.assertEqual((self.files/f'concurrent-{i}.bin').read_bytes(),b)
        with concurrent.futures.ThreadPoolExecutor(max_workers=20) as pool: list(pool.map(run,range(20)))

if __name__ == '__main__': unittest.main(verbosity=2)
