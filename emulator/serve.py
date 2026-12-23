#!/usr/bin/env python3
"""serve.py DIR [PORT] -- serves the browser edition and relays its network.

GET files of DIR; /relay is a WebSocket: the first message says {"host","port"},
then the bytes of one TCP connection go both ways.  It listens on this computer
only, takes relay requests only from its own page, and connects only to public
addresses on ports 80 and 443 (never to this computer or the home network)."""
import asyncio, base64, hashlib, ipaddress, json, mimetypes, os, socket, sys
ROOT = os.path.realpath(sys.argv[1]); PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 8020
HOSTS = {f'127.0.0.1:{PORT}', f'localhost:{PORT}'}
async def frame(r):
    a, b = await r.readexactly(2); n = b & 127
    if n == 126: n = int.from_bytes(await r.readexactly(2), 'big')
    elif n == 127: n = int.from_bytes(await r.readexactly(8), 'big')
    if n > 1 << 20 or not b & 128: raise ValueError('frame')
    m = await r.readexactly(4); d = await r.readexactly(n)
    k = int.from_bytes((m * (n // 4 + 1))[:n], 'big') ^ int.from_bytes(d, 'big') if n else 0
    return a & 15, k.to_bytes(n, 'big')
def pack(op, d):
    n = len(d); h = bytes([0x80 | op]) + (bytes([n]) if n < 126 else b'\x7e' + n.to_bytes(2, 'big') if n < 65536 else b'\x7f' + n.to_bytes(8, 'big')); return h + d
async def relay(r, w, key):
    w.write(b'HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: ' + base64.b64encode(hashlib.sha1(key.encode() + b'258EAFA5-E914-47DA-95CA-C5AB0DC85B11').digest()) + b'\r\n\r\n')
    tw = None
    try:
        op, d = await asyncio.wait_for(frame(r), 10); q = json.loads(d); host, port = str(q['host'])[:255], int(q['port'])
        if port not in (80, 443): raise PermissionError
        ai = await asyncio.get_running_loop().getaddrinfo(host, port, type=socket.SOCK_STREAM)
        ips = [a[4][0] for a in sorted(ai, key=lambda a: a[0] != socket.AF_INET)]
        if not ips or not all(ipaddress.ip_address(i).is_global for i in ips): raise PermissionError
        for ip in ips[:3]:
            try: tr, tw = await asyncio.wait_for(asyncio.open_connection(ip, port), 6); break      # the checked address, not the name again
            except (OSError, asyncio.TimeoutError): tw = None
        if not tw: raise OSError
        w.write(pack(1, b'ok')); await w.drain()
        async def down():
            while (b := await tr.read(65536)): w.write(pack(2, b)); await w.drain()
            w.write(pack(8, b'')); await w.drain()
        async def up():
            while True:
                op, d = await frame(r)
                if op == 8: return
                if op == 9: w.write(pack(10, d))
                elif op == 2: tw.write(d); await tw.drain()
                elif op == 1 and d == b'end' and tw.can_write_eof(): tw.write_eof()
        t = [asyncio.create_task(down()), asyncio.create_task(up())]; await asyncio.wait(t, return_when=asyncio.FIRST_COMPLETED)
        for x in t: x.cancel()
        await asyncio.gather(*t, return_exceptions=True)
    except (OSError, ValueError, KeyError, TypeError, PermissionError, asyncio.TimeoutError, asyncio.IncompleteReadError): 
        try: w.write(pack(1, b'no') + pack(8, b''))
        except OSError: pass
    finally:
        if tw: tw.close()
async def client(r, w):
    try:
        head = (await asyncio.wait_for(r.readuntil(b'\r\n\r\n'), 20)).decode('latin1').split('\r\n'); m, path, _ = head[0].split(' ')
        h = {k.lower(): v.strip() for k, _, v in (l.partition(':') for l in head[1:] if l)}
        def out(code, body=b'', typ='text/plain'): w.write(f'HTTP/1.1 {code}\r\nContent-Type: {typ}\r\nContent-Length: {len(body)}\r\nCache-Control: no-cache\r\nX-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n'.encode() + (b'' if m == 'HEAD' else body))
        if h.get('host') not in HOSTS or m not in ('GET', 'HEAD'): out('403 Forbidden')
        elif path == '/relay':
            if h.get('upgrade', '').lower() != 'websocket' or h.get('origin') not in {'http://' + x for x in HOSTS}: out('403 Forbidden')
            else: await relay(r, w, h.get('sec-websocket-key', ''))
        else:
            p = os.path.realpath(os.path.join(ROOT, path.split('?')[0].lstrip('/') or 'index.html'))
            if not p.startswith(ROOT + os.sep) or not os.path.isfile(p): out('404 Not Found', b'not found')
            else: out('200 OK', open(p, 'rb').read(), mimetypes.guess_type(p)[0] or 'application/octet-stream')
        await w.drain()
    except (OSError, ValueError, asyncio.TimeoutError, asyncio.IncompleteReadError, asyncio.LimitOverrunError): pass
    finally: w.close()
async def main():
    s = await asyncio.start_server(client, '127.0.0.1', PORT); print(f'DeviOS browser edition: http://127.0.0.1:{PORT}/', flush=True)
    async with s: await s.serve_forever()
try: asyncio.run(main())
except KeyboardInterrupt: pass
