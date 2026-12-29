#!/usr/bin/env python3
"""Loopback-only SSH interoperability test. No real suspend; forced benign command.
Run with a host-native client/keygen built from the pinned Dropbear source and
an OpenSSH server suitable for unprivileged loopback tests, or as root in a lab."""
import os, pathlib, subprocess, tempfile, socket, time, sys, getpass
root=pathlib.Path(__file__).resolve().parents[1]
client=root/'host-build/dropbear-2026.94/dbclient'
keygen=root/'host-build/dropbear-2026.94/dropbearkey'
user=getpass.getuser()
def run(args,**kw):
    return subprocess.run([str(x) for x in args],text=True,capture_output=True,**kw)
with tempfile.TemporaryDirectory(prefix='steam-ssh-test-') as tmp:
    d=pathlib.Path(tmp); os.chmod(d,0o700)
    ssh=d/'.ssh'; ssh.mkdir(mode=0o700)
    host=d/'host'
    assert run(['ssh-keygen','-q','-t','ed25519','-N','','-f',host]).returncode==0
    assert run([keygen,'-t','ed25519','-f',ssh/'id_ed25519']).returncode==0
    p=run([keygen,'-y','-f',ssh/'id_ed25519'])
    key=next(s for s in p.stdout.splitlines() if s.startswith('ssh-ed25519 '))
    auth=d/'authorized_keys'
    auth.write_text('restrict,from="127.0.0.1",command="/bin/echo suspend-test-only" '+key+'\n')
    auth.chmod(0o600)
    with socket.socket() as s: s.bind(('127.0.0.1',0)); port=s.getsockname()[1]
    cfg=d/'sshd_config'
    cfg.write_text(f'Port {port}\nListenAddress 127.0.0.1\nHostKey {host}\nAuthorizedKeysFile {auth}\nPidFile {d}/sshd.pid\nStrictModes no\nPasswordAuthentication no\nKbdInteractiveAuthentication no\nPubkeyAuthentication yes\nUsePAM no\nAllowUsers {user}\nPermitRootLogin prohibit-password\n')
    check=run(['/usr/sbin/sshd','-t','-f',cfg])
    if check.returncode: print('BLOCKED OpenSSH test setup:',check.stderr);sys.exit(77)
    log=d/'sshd.log'
    with log.open('w+') as f:
        server=subprocess.Popen(['/usr/sbin/sshd','-D','-e','-f',str(cfg)],stdout=f,stderr=f)
        try:
            for _ in range(30):
                try:
                    with socket.create_connection(('127.0.0.1',port),timeout=.1):break
                except OSError:
                    if server.poll() is not None:break
                    time.sleep(.1)
            known=ssh/'known_hosts'
            pub=(d/'host.pub').read_text().split()
            env={**os.environ,'HOME':tmp}
            def connect():
                return run([client,'-T','-o','BatchMode=yes','-o','StrictHostKeyChecking=yes','-i',ssh/'id_ed25519','-p',port,'-M','4',user+'@127.0.0.1','/usr/bin/sudo -n /usr/bin/systemctl suspend'],env=env,timeout=6)
            known.write_text('127.0.0.1 '+pub[0]+' '+pub[1]+'\n')
            result=connect()
            if result.returncode:
                f.flush();print(log.read_text());print(result.stderr);raise RuntimeError('authenticated SSH test failed')
            assert result.stdout.strip()=='suspend-test-only',result.stdout
            print('PASS real SSH transport, Ed25519 host pin, dedicated public key and forced benign command')
            launcher=root/'host-build/ssh_launcher'
            compile_result=run(['cc','-std=c99','-Wall','-Wextra','-Werror','-Wformat=2','-O2','-I'+str(root/'vendor'),'-DCJSON_NESTING_LIMIT=32','-DDBCLIENT="'+str(client)+'"',root/'tests/ssh_launcher.c',root/'vendor/cJSON.c','-lm','-o',launcher])
            assert compile_result.returncode==0,compile_result.stderr
            result=run([launcher,pub[1],port,user],env={**env,'HARMONY_PLUGIN_DATA':tmp},timeout=6)
            assert result.returncode==0 and 'suspend-test-only' in result.stdout and 'SSH accepted suspend' in result.stdout,(result.stdout,result.stderr)
            print('PASS actual production launcher, generated host pin, fixed arguments and exit-status handling')
            known.write_text('')
            result=connect();assert result.returncode!=0 and 'unknown' in result.stderr.lower(),result.stderr
            print('PASS unknown SSH host fails closed')
            wrong=d/'wrong';assert run(['ssh-keygen','-q','-t','ed25519','-N','','-f',wrong]).returncode==0
            wrong_pub=(d/'wrong.pub').read_text().split()
            known.write_text('127.0.0.1 '+wrong_pub[0]+' '+wrong_pub[1]+'\n')
            result=connect();assert result.returncode!=0 and 'mismatch' in result.stderr.lower(),result.stderr
            print('PASS mismatched SSH host fails closed')
            known.write_text('127.0.0.1 '+pub[0]+' '+pub[1]+'\n')
            auth.write_text('')
            result=connect();assert result.returncode!=0,result
            print('PASS unauthorized client key fails closed')
        finally:
            server.terminate()
            try:server.wait(timeout=2)
            except subprocess.TimeoutExpired:server.kill();server.wait()
