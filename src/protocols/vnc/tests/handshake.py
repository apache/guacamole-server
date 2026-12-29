#
# Licensed to the Apache Software Foundation (ASF) under one
# or more contributor license agreements.  See the NOTICE file
# distributed with this work for additional information
# regarding copyright ownership.  The ASF licenses this file
# to you under the Apache License, Version 2.0 (the
# "License"); you may not use this file except in compliance
# with the License.  You may obtain a copy of the License at
#
#   http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing,
# software distributed under the License is distributed on an
# "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
# KIND, either express or implied.  See the License for the
# specific language governing permissions and limitations
# under the License.

"""Check the libvncclient credential callback against disposable TigerVNC peers."""
import datetime as dt
import ipaddress
import os
from pathlib import Path
import secrets
import socket
import subprocess as sp
import tempfile
import time

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import rsa
from cryptography.x509.oid import NameOID

root = Path.cwd()
now = dt.datetime.now(dt.timezone.utc)
day = dt.timedelta(days=1)
pem = serialization.Encoding.PEM


def issue(name, issuer=None):
    """Issue an ephemeral CA or a server certificate with an IP address SAN."""
    key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
    subject = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, name)])
    builder = (x509.CertificateBuilder().subject_name(subject)
               .issuer_name(issuer[0].subject if issuer else subject)
               .public_key(key.public_key()).serial_number(x509.random_serial_number())
               .not_valid_before(now - day).not_valid_after(now + day)
               .add_extension(x509.BasicConstraints(ca=not issuer, path_length=None), True))
    if issuer:
        builder = builder.add_extension(x509.SubjectAlternativeName(
            [x509.IPAddress(ipaddress.ip_address(name))]), False)
    return builder.sign(issuer[1] if issuer else key, hashes.SHA256()), key


def test_server(tmp, env, display, endpoint, authority, cases):
    """Run positive and negative cases against the same disposable server."""
    cert, key = issue(endpoint, authority)
    (tmp/'cert').write_bytes(cert.public_bytes(pem))
    (tmp/'key').write_bytes(key.private_bytes(pem, serialization.PrivateFormat.PKCS8,
                                               serialization.NoEncryption()))
    crl = (x509.CertificateRevocationListBuilder().issuer_name(authority[0].subject)
           .last_update(now - day).next_update(now + day))
    for status in ('valid', 'revoked'):
        if status == 'revoked':
            entry = (x509.RevokedCertificateBuilder().serial_number(cert.serial_number)
                     .revocation_date(now - dt.timedelta(minutes=5)).build())
            crl = crl.add_revoked_certificate(entry)
        (tmp/status).write_bytes(crl.sign(authority[1], hashes.SHA256()).public_bytes(pem))
    with socket.socket() as probe:
        probe.bind(('127.0.0.1', 0))
        port = str(probe.getsockname()[1])
    args = ['Xtigervnc', display, '-localhost', '-nolisten', 'tcp', '-auth', env['XAUTHORITY'],
            '-geometry', '800x600', '-rfbport', port, '-SecurityTypes', 'X509Vnc',
            '-X509Cert', 'cert', '-X509Key', 'key', '-PasswordFile', 'passwd']
    with sp.Popen(args, cwd=tmp, env=env) as server:
        try:
            for _ in range(150):
                if server.poll() is not None:
                    raise RuntimeError('TigerVNC exited')
                if not sp.run(['xdpyinfo'], env=env, stdout=sp.DEVNULL, stderr=sp.DEVNULL).returncode:
                    break
                time.sleep(.1)
            else:
                raise TimeoutError('TigerVNC startup')
            for title, ca, status, valid in cases:
                options = dict(env)
                if not valid:
                    options['TEST_VNC_UNTRUSTED'] = '1'
                if status:
                    options['TEST_VNC_CRL'] = str(tmp/status)
                result = sp.run([root/'test-x509', '127.0.0.1:'+port, tmp/ca],
                                env=options, timeout=30)
                if result.returncode:
                    raise RuntimeError(title)
                print('PASS', title, flush=True)
        finally:
            server.terminate()


with tempfile.TemporaryDirectory() as directory:
    tmp = Path(directory)
    display = next(':'+str(i) for i in range(125,190)
                   if not Path(f'/tmp/.X11-unix/X{i}').exists() and not Path(f'/tmp/.X{i}-lock').exists())
    pw = secrets.token_hex(4)
    env = dict(os.environ, HOME=directory, XAUTHORITY=str(tmp/'auth'), DISPLAY=display,
               TMPDIR=directory, TEST_VNC_PASSWORD=pw)
    for var in ['TEST_VNC_CRL', 'TEST_VNC_UNTRUSTED']:
        env.pop(var, None)
    sp.run(['xauth','add',display,'.',secrets.token_hex(16)], env=env, check=True)
    (tmp/'passwd').write_bytes(sp.check_output(['tightvncpasswd','-f'], input=(pw+'\n').encode()))
    ca = issue('Test CA')
    (tmp/'ca').write_bytes(ca[0].public_bytes(pem))
    (tmp/'other').write_bytes(issue('Other CA')[0].public_bytes(pem))
    test_server(tmp, env, display, '127.0.0.1', ca, [
        ('trusted CA', 'ca', None, True),
        ('untrusted CA rejected', 'other', None, False),
        ('clean CRL', 'ca', 'valid', True),
        ('revoked certificate rejected', 'ca', 'revoked', False)])
    test_server(tmp, env, display, '127.0.0.2', ca, [
        ('mismatched address rejected', 'ca', None, False)])
