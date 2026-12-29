#!/usr/bin/env python3
"""Loopback TLS fake projector: POLO PIN, strict key pin and both HDMI URI commands.
Requires openssl. No actual projector or Unix sockets."""
import hashlib, json, pathlib, queue, socket, ssl, subprocess, sys, threading
BIN, WORK = sys.argv[1], pathlib.Path(sys.argv[2])
WORK.mkdir(parents=True, exist_ok=True)
subprocess.run([BIN,'unit'],check=True)
subprocess.run([BIN,'init'],check=True)
def numbers(cert):
    # All fixture certificates are RSA with exponent 65537.
    modulus=subprocess.check_output(['openssl','x509','-in',str(cert),'-noout','-modulus'],text=True).strip().split('=',1)[1]
    return bytes.fromhex(modulus).lstrip(b'\0')+b'\x01\x00\x01'
client_pem=WORK/'client.pem'
subprocess.run(['openssl','x509','-inform','DER','-in',str(WORK/'data/cert.der'),'-out',str(client_pem)],check=True)
def create_tv(name):
    cert,key=WORK/(name+'.pem'),WORK/(name+'.key')
    subprocess.run(['openssl','req','-x509','-newkey','rsa:2048','-nodes','-keyout',str(key),'-out',str(cert),'-days','2','-subj','/CN=fake-tv'],check=True,capture_output=True)
    return cert,key
def context(cert,key):
    c=ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER);c.maximum_version=ssl.TLSVersion.TLSv1_2
    c.load_cert_chain(str(cert),str(key));c.load_verify_locations(str(client_pem));c.verify_mode=ssl.CERT_REQUIRED
    return c
def frame(f):
    n=shift=0
    while True:
        b=f.read(1)
        if not b:raise EOFError
        n|=(b[0]&127)<<shift
        if not b[0]&128:break
        shift+=7
    return f.read(n)
def send(s,b): assert len(b)<128;s.sendall(bytes([len(b)])+b)
def server(port,ctx,fn):
    ready=threading.Event();errors=queue.Queue()
    def run():
        try:
            with socket.socket() as srv:
                srv.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1);srv.bind(('127.0.0.1',port));srv.listen();srv.settimeout(12);ready.set()
                c,_=srv.accept();c.settimeout(8)
                with ctx.wrap_socket(c,server_side=True) as tls:fn(tls,tls.makefile('rb'))
        except BaseException as e:errors.put(e);ready.set()
    t=threading.Thread(target=run,daemon=True);t.start();assert ready.wait(3)
    if not errors.empty():raise errors.get()
    def finish():
        t.join(15);assert not t.is_alive()
        if not errors.empty():raise errors.get()
    return finish
cert,key=create_tv('tv')
secret=hashlib.sha256(numbers(client_pem)+numbers(cert)+b'\x12\x34').digest()
pin=secret[:1].hex()+'1234'
def pair(tls,f):
    for _ in range(3): assert frame(f);send(tls,b'\x08\x02\x10\xc8\x01')
    assert frame(f).endswith(secret)
    send(tls,b'\x08\x02\x10\xc8\x01')
finish=server(6467,context(cert,key),pair)
subprocess.run([BIN,'pair'],input=pin.encode(),check=True,timeout=20);finish()
assert json.loads((WORK/'status').read_text())['stage']=='done'
print('PASS real TLS mutual authentication and POLO PIN challenge')
def ctrl(tls,f):
    send(tls,b'\x0a\x03\x08\xee\x04');assert frame(f)[0]==10
    send(tls,b'\x12\x03\x08\xee\x04');assert frame(f)[0]==18
    for hw in ('HW2','HW3'):
        data=frame(f);assert data[:2]==b'\xd2\x05' and data.endswith(('content://android.media.tv/passthrough/com.mediatek.tis%2F.HdmiInputService%2F'+hw).encode()),data
finish=server(6466,context(cert,key),ctrl)
subprocess.run([BIN,'worker-control','1','2'],check=True,timeout=15);finish()
print('PASS direct HDMI1/2 through isolated worker on one authenticated control session')
# A new process must read persisted key and pin and open a fresh session.
def reconnect(tls,f):
    send(tls,b'\x0a\x03\x08\xee\x04');assert frame(f)[0]==10
    send(tls,b'\x12\x03\x08\xee\x04');assert frame(f)[0]==18
    assert frame(f).endswith(b'HW3')
finish=server(6466,context(cert,key),reconnect)
subprocess.run([BIN,'control','2'],check=True,timeout=15);finish()
print('PASS reconnect using persisted identity and projector key')
other_cert,other_key=create_tv('other')
def reject(tls,f):
    send(tls,b'\x0a\x03\x08\xee\x04')
    try: d=frame(f)
    except (EOFError,OSError):return
    assert not d,'unexpected data from client with wrong projector key'
finish=server(6466,context(other_cert,other_key),reject)
assert subprocess.run([BIN,'control','1'],timeout=15).returncode!=0
finish()
print('PASS mismatched projector certificate rejected before commands')
