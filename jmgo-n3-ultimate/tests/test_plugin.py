#!/usr/bin/env python3
"""Loopback only; tests drive the real daemon over the documented UNIX datagrams."""
import json, os, pathlib, queue, shlex, socket, subprocess, tempfile, threading, time, unittest
ROOT = pathlib.Path(__file__).resolve().parents[1]
ID = 'jmgo-n3-ultimate'
MAC = '02:11:22:33:44:55'
def key(k, down):
    return bytes.fromhex('09 12 07 0a 05 08 db 0f 10' if k==0xdb else f'08 12 06 0a 04 08 {k:02x} 10')+bytes([down])

class Fake:
    def __init__(self, directory, binary, bt, listen=True):
        self.path = pathlib.Path(directory)
        self.bt = bt
        self.bt.settimeout(.5)
        self.reply=socket.socket(socket.AF_UNIX,socket.SOCK_DGRAM)
        self.reply.bind(str(self.path/'hub.sock'));self.reply.settimeout(2)
        self.client=socket.socket(socket.AF_UNIX,socket.SOCK_DGRAM)
        self.server=socket.socket()
        self.server.bind(('127.0.0.1',0))
        self.port=self.server.getsockname()[1]
        self.packets=queue.Queue()
        self.probes=queue.Queue()
        self.stop=False
        if listen:self.start_server()
        self.log=open(self.path/'log','w+')
        self.p=subprocess.Popen([str(binary),str(self.path/'plugin.sock')],env={**os.environ,'HARMONY_HUB_SOCKET':str(self.path/'hub.sock')},stdout=self.log,stderr=subprocess.STDOUT)
        limit=time.monotonic()+3
        while not (self.path/'plugin.sock').exists():
            if self.p.poll() is not None or time.monotonic()>limit: raise RuntimeError('daemon failed to start')
            time.sleep(.01)
    def start_server(self):
        self.server.listen(); self.server.settimeout(.1)
        self.thread=threading.Thread(target=self.serve,daemon=True);self.thread.start()
    def serve(self):
        while not self.stop:
            try:c,_=self.server.accept()
            except (socket.timeout,OSError):continue
            with c:
                c.settimeout(3)
                data=b''
                while True:
                    b=c.recv(64)
                    if not b:break
                    data+=b
                if data:self.packets.put((time.monotonic(),data))
                else:self.probes.put(time.monotonic())
    def send(self,command, id='1',action='tap',**config):
        payload={'id':id,'plugin_id':ID,'device_id':'7','command':command,'action':action,'ts':int(time.monotonic()*1000),'config':{'host':'127.0.0.1','mac':MAC,'port':self.port,**config}}
        self.raw(json.dumps(payload).encode())
    def raw(self,b): self.client.sendto(b,str(self.path/'plugin.sock'))
    def failure(self,id):
        obj=json.loads(self.reply.recv(4096))
        assert obj['id']==id and obj['ok'] is False,obj
        return obj['reason']
    def read_keys(self,seq,timeout=4):
        observed=[]
        for k in seq:
            t1,p=self.packets.get(timeout=timeout);t2,r=self.packets.get(timeout=timeout)
            assert (p,r)==(key(k,1),key(k,0)), (p.hex(),r.hex(),k)
            assert t2-t1>=.105,(t2-t1,k)
            observed.append((t1,t2))
        return observed
    def empty(self,delay=.2):
        try: item=self.packets.get(timeout=delay)
        except queue.Empty:return
        raise AssertionError(f'unexpected packet {item}')
    def close(self):
        self.p.terminate();self.p.wait(timeout=2)
        self.stop=True;self.server.close()
        if hasattr(self,'thread'):self.thread.join(timeout=1)
        self.client.close();self.reply.close()
        self.log.seek(0); log=self.log.read();self.log.close()
        if self.p.returncode!=0:raise AssertionError(log)
        return log

class Plugin(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp=tempfile.TemporaryDirectory(prefix='jmgo-test-')
        cls.root=pathlib.Path(cls.tmp.name)
        cls.bt=socket.socket(socket.AF_UNIX,socket.SOCK_DGRAM);cls.bt.bind(str(cls.root/'bt.sock'))
        cls.binary=cls.root/'jmgo'
        subprocess.run([*shlex.split(os.environ.get('CC','cc')),'-std=c99','-Wall','-Wextra','-Werror','-O2','-I'+str(ROOT/'common' if (ROOT/'common').is_dir() else ROOT.parent/'common'),'-DBT_SOCKET="'+str(cls.root/'bt.sock')+'"','-DJMGO_TEST_REMOTE','-DJMGO_TEST_PORT_OVERRIDE',str(ROOT/'jmgo.c'),str(ROOT/'tests/remote_stub.c'),'-o',str(cls.binary)],check=True)
    @classmethod
    def tearDownClass(cls):cls.bt.close();cls.tmp.cleanup()
    def setUp(self):
        self.dir=tempfile.TemporaryDirectory(dir=self.root)
        self.bt.setblocking(False)
        while True:
            try:self.bt.recv(100)
            except BlockingIOError:break
        self.f=Fake(self.dir.name,self.binary,self.bt,listen=self._testMethodName not in ('test_poweron_explicit_hdmi','test_boot_cancel_and_responsive_validation'))
    def tearDown(self):self.f.close();self.dir.cleanup()
    def wake(self,mac='02:11:22:33:44:55'):
        reverse=bytes.fromhex(mac.replace(':',''))[::-1].hex().upper()
        observed=[]
        for i in range(29):
            p=self.bt.recv(100).decode()
            self.assertEqual(p,f'adv 0FFF4600{i%5+1:02X}{reverse}FFFFFFFFFF 250\n')
            observed.append(time.monotonic())
        self.assertGreater(observed[-1]-observed[0],7.65)
        self.assertLess(observed[-1]-observed[0],8.25)
        return observed
    def test_wake_payload_and_no_repeats(self):
        self.f.send('Wake',id='wake',mac='11:22:33:44:55:66')
        self.f.send('Wake',id='repeat',action='repeat',mac='11:22:33:44:55:66')
        self.f.send('Wake',id='release',action='release',mac='11:22:33:44:55:66')
        self.wake('11:22:33:44:55:66')
        self.f.empty(.5)
        with self.assertRaises(socket.timeout):self.bt.recv(100)
    def test_hdmi_macro_timing(self):
        self.f.send('LegacyInputHdmi1')
        k=self.f.read_keys([0x16]*4+[0x17,0x14,0x17,0x14,0x17])
        for idx,delay in enumerate([.3,.3,.3,2.3,2,.3,2,.3]):
            self.assertGreaterEqual(k[idx+1][0]-k[idx][1],max(0,delay-.015))
        self.f.empty()
    def test_power_off_and_repeat_filter(self):
        self.f.send('PowerOff',id='off',action='press')
        self.f.send('PowerOff',action='repeat')
        self.f.send('PowerOff',action='release')
        k=self.f.read_keys([0xdb,0x14,0x17])
        self.assertGreaterEqual(k[1][0]-k[0][1],.235)
        self.assertGreaterEqual(k[2][0]-k[1][1],.235)
        self.f.empty()
    def test_poweron_explicit_hdmi(self):
        self.f.send('PowerOn',boot_timeout_ms=20000,boot_min_ms=10000)
        self.f.send('LegacyInputHdmi1',id='input')
        w=self.wake()
        self.f.start_server()
        k=self.f.read_keys([0x16]*4+[0x17,0x14,0x17,0x14,0x17],timeout=10)
        a=self.f.probes.get(timeout=2);b=self.f.probes.get(timeout=2)
        self.assertGreaterEqual(b-a,.95)
        self.assertGreaterEqual(k[0][0]-w[0],9.8)
        self.f.send('LegacyInputHdmi1',id='explicit-again')
        self.f.read_keys([0x16]*4+[0x17,0x14,0x17,0x14,0x17]);self.f.empty()
    def test_boot_cancel_and_responsive_validation(self):
        self.f.send('PowerOn',boot_timeout_ms=60000,boot_min_ms=0,auto_hdmi1=True)
        self.wake()
        t=time.monotonic();self.f.send('Up',id='bad',mac='INVALID')
        self.assertIn('invalid',self.f.failure('bad'));self.assertLess(time.monotonic()-t,.5)
        self.f.send('Up',id='busy')
        self.assertIn('busy',self.f.failure('busy'))
        self.f.send('PowerOff',id='off')
        self.f.start_server()
        self.f.read_keys([0xdb,0x14,0x17],timeout=8);self.f.empty()
    def test_already_on_and_hostname(self):
        self.f.send('PowerOn',auto_hdmi1=True)
        self.f.probes.get(timeout=3)
        self.f.empty(.5)
        with self.assertRaises(socket.timeout):self.bt.recv(100)
        self.f.send('Right',host='localhost',auto_hdmi1='ignored')
        self.f.read_keys([0x16])
    def test_validation_and_tcp_failure(self):
        for i,invalid in enumerate([{'mac':'00:00:00:00:00:00'},{'mac':'01:22:33:44:55:GG'},{'host':'224.0.0.1'},{'host':'255.255.255.255'},{'port':65536},{'port':'2junk'},{'boot_timeout_ms':-1}]):
            self.f.send('Up',id=str(i),**invalid)
            self.assertIn('invalid',self.f.failure(str(i)))
        self.f.raw(b'{')
        valid={'id':'oversize','plugin_id':ID,'device_id':'7','command':'Up','action':'tap',
               'config':{'host':'127.0.0.1','mac':MAC,'port':self.f.port},'padding':''}
        base=len(json.dumps(valid,separators=(',',':')).encode())
        for size in (4096,5000):
            valid['padding']='a'*(size-base)
            data=json.dumps(valid,separators=(',',':')).encode()
            self.assertEqual(len(data),size);self.f.raw(data)
        self.f.send('Unknown',id='unknown')
        self.assertIn('unsupported',self.f.failure('unknown'))
        with socket.socket() as dead:
            dead.bind(('127.0.0.1',0))
            self.f.send('LegacyInputHdmi1',id='tcp',port=dead.getsockname()[1])
            self.assertIn('TCP',self.f.failure('tcp'))
        self.f.empty()
        self.f.send('Right')
        self.f.read_keys([0x16])
    def test_home_single_connection(self):
        start=time.monotonic()
        self.f.send('Home')
        t,data=self.f.packets.get(timeout=4)
        self.assertEqual(data,key(0x03,1)+key(0x03,0))
        self.assertGreaterEqual(t-start,1.08)
        self.f.empty()
        self.f.send('Left',action='press')
        self.f.send('Left',action='repeat')
        self.f.send('Back')
        self.f.read_keys([0x15,0x15,0x04])
    def test_missing_bt_and_recovery(self):
        # Temporarily remove the filesystem name; the already-bound listener stays open.
        path=self.root/'bt.sock'; moved=self.root/'bt-moved.sock'
        path.rename(moved)
        try:
            self.f.send('Wake',id='no-bt')
            self.f.reply.settimeout(12)
            self.assertIn('hub_btstack',self.f.failure('no-bt'))
        finally:moved.rename(path)
        self.f.send('OK');self.f.read_keys([0x17])
    def test_navigation_and_shutdown_release(self):
        self.f.send('Up',action='press')
        self.f.send('Up',action='repeat')
        self.f.send('Down',action='tap')
        self.f.send('OK',action='repeat')
        self.f.send('Up',action='release')
        self.f.read_keys([0x13,0x14]);self.f.empty()
        self.f.send('PowerMenu')
        _,p=self.f.packets.get(timeout=2);self.assertEqual(p,key(0xdb,1))
        self.f.p.terminate()
        _,p=self.f.packets.get(timeout=2);self.assertEqual(p,key(0xdb,0))
        self.assertEqual(self.f.p.wait(timeout=2),0)

if __name__=='__main__':unittest.main(verbosity=2)
