"""The Gotek touchscreen's side of the Fleet, against fleetsrv. SPDX-License-Identifier: MIT"""
import json, os, socket, struct, sys, time, urllib.parse, urllib.request, urllib.error, zlib
IP = '10.77.0.2'; bad = 0
def check(what, ok, more=''):
    global bad
    print('ok  ' if ok else 'FAIL', what, more if not ok or more else ''); bad += not ok
def talk(data, wait=12, src=None, closed=True):
    s = socket.create_connection((IP, 3333), 5); s.settimeout(wait); got = b''
    try:
        s.sendall(data)
        while True:
            b = s.recv(4096)
            if not b: break
            got += b
            if got[:3] == b'SV1' and len(got) == 238: s.sendall(b'\1')
    except ConnectionResetError: got += b'<RESET>'
    s.close(); return got
cmd = lambda c, more=b'': talk(b'\xff' * 4 + bytes([c]) + more)
name = lambda n: cmd(6, bytes([len(n)]) + n)
push = lambda d: talk(struct.pack('>I', len(d)) + d)
def http(path, method='GET', data=None):
    try: return urllib.request.urlopen(urllib.request.Request(f'http://{IP}{path}', data, method=method), timeout=10).read()
    except urllib.error.HTTPError as e: return b'%d ' % e.code + e.read()
ls = lambda: {f['n']: f['s'] for f in json.loads(http('/api/list?dir=adf/Fleet'))['files']}
get = lambda n: http('/api/get?path=' + urllib.parse.quote('adf/Fleet/' + n))
udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); udp.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
udp.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1); udp.bind(('', 51703))
def hello(sec, want=lambda j: True):
    end = time.time() + sec
    while time.time() < end:
        udp.settimeout(max(.01, end - time.time()))
        try: b, a = udp.recvfrom(2000)
        except socket.timeout: break
        if a[0] == IP and len(b) < 600 and want(json.loads(b)): return json.loads(b)
def amiga(w, d): open('cmd.tmp', 'w').write(f'{w} {d}'); os.rename('cmd.tmp', 'cmd.txt'); time.sleep(.3)
uae = lambda: http('/api/get?path=config/T.uae')
disk = lambda n: bytes([n]) * 1000 + os.urandom(900120)
A, B, C = disk(1), disk(2), disk(3)

j = hello(14); print(j)
check('beacon', j and j['id'] == 'FF0000ABCD07' and j['board'] == 'fluxdrive' and j['ip'] == IP and j['df1'] == 1 and not j['loaded'])
while hello(.1): pass
udp.sendto(b'{"gti":1,"id":"x","role":"panel"}', ('10.77.0.255', 51703))
check('answers a screen', hello(2.5) is not None)
check('claim', cmd(0x0A, bytes(6) + b'\0\x04Test') == b'\1')
check('name', name(b'Turrican II: \xc3\xa9/1.adf') == b'\1')
t = time.time(); r = push(A); dt = time.time() - t
check('push', r[:1] == b'\1' and len(r) == 5, f'{dt:.2f} s'); u = struct.unpack('<I', r[1:])[0]
j = hello(3, lambda j: j['loaded']); check('beacon after push', j and j['disk'] == 'Turrican II_ \u00e9_1.adf' and j['load_id'] == u, str(j and j['disk']))
check('file', get('Turrican II_ é_1.adf') == A, str(ls()))
s = cmd(2); check('state', len(s) == 21 and s[:2] == b'ST' and struct.unpack('<I', s[3:7])[0] == u and struct.unpack('<I', s[17:])[0] == 901120)
s = cmd(1); check('saves', len(s) == 238 and struct.unpack('<I', s[4:8])[0] == u and struct.unpack('<I', s[234:])[0] == zlib.crc32(s[14:234]))
name(b'Turrican II: \xc3\xa9/1.adf'); r = push(A); check('same disk again: no second file, new number', r[:1] == b'\1' and struct.unpack('<I', r[1:])[0] != u and len(ls()) == 1)
amiga('touch', 0); name(b'Turrican II: \xc3\xa9/1.adf'); r = push(A)
check('played disk is kept', r[:1] == b'\1' and len(ls()) == 2 and get('Turrican II_ é_1.adf') != A and get('Turrican II_ é_1 (2).adf') == A, str(ls()))
check('DF1 chosen', cmd(0x11, b'\1') == b'\1'); name(b'Two'); check('push DF1', push(B)[:1] == b'\1')
j = json.loads(http('/api/info')); check('both drives', j['df'] == ['Turrican II_ é_1 (2).adf', 'Two.adf'], str(j))
check('.uae has both', b'floppy1=amiga/adf/Fleet/Two.adf' in uae(), str(uae()))
name(b'Two'); check('the file of DF1 for DF0: a copy', push(B)[:1] == b'\1' and 'Two (2).adf' in ls())
check('no name', push(C)[:1] == b'\1' and 'Disk.adf' in ls())
for n in (b'../../rom/x', b'...', b'', b'\xff\xfe', b'CON<>|"', b'x' * 255): name(n); check(f'name {n[:12]}', push(C)[:1] == b'\1')
print(sorted(ls()))
check('wrong size', push(bytes(1802240)) == b'\0'); check('size 0', talk(b'\0\0\0\0') == b'\0')
check('protect', cmd(0x10, b'\1') == b'\0'); check('unknown', cmd(0x55) == b'\0'); check('drive 2', cmd(0x11, b'\2') == b'\0')
n0 = len(ls()); s = socket.create_connection((IP, 3333)); s.sendall(struct.pack('>I', 901120) + bytes(300000))
time.sleep(.3); check('second push meanwhile: no', push(C) == b'\0'); s.close(); time.sleep(.3)
check('broken off: no file', len(ls()) == n0); check('and the next one goes', push(C)[:1] == b'\1')
ss = [socket.create_connection((IP, 3333)) for _ in range(4)]; time.sleep(6)
check('silent connections are dropped', cmd(2)[:2] == b'ST'); [x.close() for x in ss]
amiga('lock', 1); t = time.time(); check('menu has the drives: no', cmd(3) == b'\0' and time.time() - t < 3); amiga('lock', 0)
check('eject', cmd(3) == b'\1' and cmd(0x13, b'\1') == b'\1'); check('.uae follows', b'floppy0=\n' in uae().replace(b'\r', b''), str(uae())); check('empty', json.loads(http('/api/info'))['df'] == ['', ''])
check('beacon empty', hello(3, lambda j: not j['loaded'] and not j['loaded1']) is not None)
p = urllib.parse.quote('adf/Fleet/Two.adf')
check('page: insert', http(f'/api/insert?drive=0&path={p}', 'POST') == b'ok' and json.loads(http('/api/info'))['df'][0] == 'Two.adf')
check('beacon follows the page', hello(3, lambda j: j['disk'] == 'Two.adf') is not None)
check('page: the same in DF1: no', http(f'/api/insert?drive=1&path={p}', 'POST')[:3] == b'409')
check('page: other folder: no', http('/api/insert?drive=0&path=config/a.uae', 'POST')[:3] == b'403' and http('/api/insert?drive=0&path=adf/../rom/x', 'POST')[:3] == b'403')
check('page: drive 7: no', http('/api/eject?drive=7', 'POST')[:3] == b'403')
for u in ('/api/disk/wp?drive=0&on=1', '/api/disk?drive=0', '/api/insert?drive=0', '/api/ejectx?drive=0'):    # the first: a new screen's write protect
    r = http(u, 'POST'); check('not an eject: ' + u, r != b'ok' and json.loads(http('/api/info'))['df'][0] == 'Two.adf', str(r))
check('page: eject', http('/api/eject?drive=0', 'POST') == b'ok'); check('page: reset', http('/api/reset', 'POST') == b'ok' and 'RESET 1' in open('srv.log', encoding='latin-1').read())
amiga('menu', 0); l = json.loads(http('/api/list?dir=adf'))['files']; check('F12: new blank disk, into DF0', json.loads(http('/api/info'))['df'][0] == 'Empty1.adf' and any(f['n'] == 'Empty1.adf' and f['s'] == 901120 for f in l))
check('beacon follows F12', hello(3, lambda j: j['disk'] == 'Empty1.adf') is not None)
amiga('touch', 0); amiga('menu', 1); b = http('/api/get?path=adf/Empty1.adf'); check('F12: eject saves what was written', json.loads(http('/api/info'))['df'][0] == '' and b[5000] == 0xff)
check('upload still works', http('/api/up?path=adf/u.adf', 'PUT', A) == b'ok' and http('/api/get?path=adf/u.adf') == A)
for port in (80, 445, 5357, 3333): socket.create_connection((IP, port), 3).close()
print('port 80, 445, 5357, 3333 open'); open('page.html', 'wb').write(http('/'))
for i in range(40): cmd(2)
for i in range(10): name(b'Again'); r = push(C); assert r[:1] == b'\1', i
check('ten more disks', True); print(bad, 'failed'); sys.exit(bad > 0)
