#!/usr/bin/env python3
"""A server that lies: for testing clients (see tests/clientfuzz.c).

    hostile.py PORT CERT.pem KEY.pem [SEED]

It answers every request, and says things nobody asked about, with fields
that are often of the right kind and often not."""
import os, random, re, socket, ssl, struct, sys, threading, time

here = os.path.dirname(os.path.abspath(__file__))
proto = open(os.path.join(here, '../server/src/proto.rs')).read()
F = {n: int(v, 0) for n, v in re.findall(r'const (F_\w+): u16 = (\w+);', proto)}
E = sorted(int(v, 0) for n, v in re.findall(r'const (E_\w+): u16 = (\w+);', proto))
R = random.Random(int(sys.argv[4]) if len(sys.argv) > 4 else 1)
SQ = [a + b for a in 'abcdefgh' for b in '12345678']
u16, u32, u64 = (lambda n: struct.pack('>H', n & 0xffff)), (lambda n: struct.pack('>I', n & 0xffffffff)), (lambda n: struct.pack('>Q', n & (2**64 - 1)))
junk = lambda n: bytes(R.getrandbits(8) for _ in range(n))
uid = lambda: R.choice([0, 1, 1, 2, 2, 3, 4, 5, 0xffffffff])

def text():
    return R.choice([b'', b'hi', b'Fuzz: hello :grin: https://example.org/a?b=1). :nope: :', b'%s%n%d%x' * 3, b'\xff\xfe\x80bad', b'\x1b[31mred\x07\r\n\t', b'x' * R.choice([98, 99, 100, 119, 255, 256, 1000]),
                     '日本語 é ✓ 🎉 '.encode() * R.randint(1, 30), b'sent you a file\nKF1 ' + b'ab' * 16 + b' ' + b'cd' * 32 + b' ' + R.choice([b'5', b'99999999999999999999', b'0']) + b'\n' + R.choice([b'x.txt', b'../x', b'.x', b'']), b'/../../etc/passwd', b'..', b'a/b', b'word ' * R.randint(1, 500), junk(R.randint(0, 60))] + [b"short", b"Someone", b"hello there"] * 3)

def game():
    kind = R.choice(['chess', 'checkers', 'ships', 'poker', 'go', 'go', 'four'])
    verb = R.choice(['invite white', 'invite black', 'invite black', 'accept', 'accept', 'decline', 'resign', 'draw', 'move ' + R.choice(SQ) + R.choice(SQ), 'move ' + R.choice(SQ) + R.choice(SQ) + 'q', 'move e2', 'move', 'ready ' + 'ab' * 32,
                     f'shot {R.randint(-5, 120)}', f'hit {R.randint(-2, 101)} {R.randint(-1, 5)}', 'reveal ' + '.' * 100 + ' ' + '0' * 32, 'reveal x y', 'shot 99999999999999', f'put {R.randint(-2, 90)}', f'put {R.randint(0, 7)}', 'pass', 'pass', 'put x', 'invite black 13', 'invite white 9', 'invite black 9999'])
    return f"{kind} {R.choice(['g1', 'g2', 'g3', seen_id])} {verb}".encode()
seen_id = 'g1'

def field(name):
    def user(): return u32(uid()) + u16(R.choice([0, 1, 10, 11, 0xffff, 0xfffe])) + u32(R.getrandbits(32)) + text()[:R.choice([5, 20, 200])]
    def line():
        n = text()[:R.randint(0, 120)]
        return u64(R.choice([0, 1766900000, 2**63])) + bytes([R.randint(0, 2)]) + u16(R.choice([len(n), len(n), len(n) + 5, 65535])) + n + text()
    def pic():
        w, h = R.choice([(1, 1), (240, 180), (240, 240), (3, 200), (0, 5), (65535, 65535), (241, 2)])
        return u16(w) + u16(h) + junk(16) * ((min(w, 300) * min(h, 300) * 3) // 16 + R.choice([0, 0, 1])) + b'\0' * ((min(w, 300) * min(h, 300) * 3) % 16)
    def stroke(): return bytes([R.randint(0, 9), R.randint(0, 40)]) + b''.join(u16(R.choice([0, 639, 100, 65535])) + u16(R.randint(0, 500)) for _ in range(R.choice([0, 1, 2, 30, 512, 513]))) + junk(R.choice([0, 0, 1]))
    kinds = {'F_USER': user, 'F_LINE': line, 'F_STROKE': stroke, 'F_USER_ID': lambda: u32(uid()), 'F_ROOM_ID': lambda: u32(R.choice([0, 1, 1, 2, 3, 9])), 'F_DATA': lambda: R.choice([pic(), pic(), junk(32), junk(16) * 256, b'']),
             'F_MSG_ID': lambda: u64(R.randint(0, 12)), 'F_REPLY_TO': lambda: u64(R.randint(0, 12)), 'F_TIME': lambda: u64(R.choice([0, 1766900000, 2**64 - 1])), 'F_COUNT': lambda: u32(R.choice([0, 1, 2, 9, 0xffffffff])),
             'F_ROOM': lambda: u32(R.randint(0, 4)) + u32(R.choice([1, 0x80000001, 0xffffffff])) + text()[:80], 'F_ENTRY': lambda: bytes([R.randint(0, 2)]) + u64(R.getrandbits(R.choice([8, 40, 64]))) + u64(0) + text()[:300],
             'F_POST': lambda: u32(R.randint(0, 9)) + u32(R.randint(0, 9)) + u64(5) + u16(R.choice([3, 0, 9000])) + text(), 'F_AVATAR': lambda: junk(16) * R.choice([256, 256, 255, 0]), 'F_ASSET': lambda: bytes([R.randint(0, 3)]) + u64(R.choice([5, 4096])) + R.choice([b'grin', b'join', text()[:40]]),
             'F_PUBKEY': lambda: junk(R.choice([32, 32, 31, 0])), 'F_SEALED': lambda: b'\x01' + junk(R.choice([0, 32, 112, 400])), 'F_KEY': lambda: junk(R.choice([32, 40, 60])) + text(), 'F_OPTION': lambda: u32(R.getrandbits(32)) + text()[:90],
             'F_TOKEN': lambda: junk(R.choice([8, 16, 16])), 'F_PORT': lambda: u16(R.choice([0, 9, 10700])), 'F_AUDIO': lambda: junk(R.choice([0, 1, 40, 200, 1300])), 'F_FLAGS': lambda: u32(R.randint(0, 3)), 'F_KIND': lambda: bytes([R.randint(0, 3)]),
             'F_DROP': lambda: junk(R.choice([16, 16, 5])), 'F_INVITE': lambda: u32(R.randint(0, 9)) + u64(R.choice([5, 1766900000, 2**64 - 1])) + text()[:40] + R.choice([b'\n', b'\n', b'']) + text()[:100], 'F_AUTHOR': lambda: R.choice([b'someone', b'x', text()]), 'F_ACCOUNT': lambda: u32(R.randint(0, 3)) + R.choice([b'someone', b'x', text()[:60]]), 'F_PERMS': lambda: u32(R.choice([0, 0x1fff, 0xffffffff])), 'F_SIZE': lambda: u64(R.choice([0, 5, 2**63])), 'F_OFFSET': lambda: u64(R.choice([0, 7])), 'F_EMOTE': lambda: bytes([R.randint(0, 2)]), 'F_STATUS': lambda: u32(uid()) + u32(R.randint(0, 3))}
    d = kinds[name]() if name in kinds and R.random() < .93 else R.choice([text(), text(), junk(R.randint(0, 12)), u32(R.getrandbits(32))])
    return u16(F[name]) + u32(len(d)) + d

def frame(ty, txn, fields, broken=False):
    b = u16(ty) + u32(txn) + b''.join(fields)
    if broken and len(b) > 20: b = b[:R.randint(6, len(b))]
    return u32(len(b)) + b

COMMON = ['F_USER_ID', 'F_ROOM_ID', 'F_TEXT', 'F_NICK', 'F_MSG_ID', 'F_FLAGS']
def something(ty, txn):
    if ty == 0x11d and R.random() < .9: return frame(ty, txn, [field('F_USER_ID'), u16(F['F_NICK']) + u32(3) + b'Bob', u16(F['F_TEXT']) + u32(len(g := game())) + g])
    names = [n for n in COMMON if R.random() < .8] + R.choices(list(F), k=R.randint(0, 5))
    many = R.choice(['F_USER', 'F_LINE', 'F_ENTRY', 'F_ROOM', 'F_POST', 'F_ASSET', 'F_STROKE', 'F_KEY', 'F_OPTION', 'F_USER_ID', 'F_DATA', 'F_PUBKEY', 'F_INVITE', 'F_ACCOUNT' if 'F_ACCOUNT' in F else 'F_USER'])
    extra = [many] * R.choice([0, 1, 3, 12])
    if many == 'F_LINE': extra = [x for _ in extra for x in ('F_LINE', 'F_MSG_ID', 'F_FLAGS', 'F_REPLY_TO', 'F_QUOTE')]
    return frame(ty, txn, [field(n) for n in names + extra], R.random() < .05)

def read(c, n):
    b = b''
    while len(b) < n:
        x = c.recv(n - len(b))
        if not x: raise OSError('gone')
        b += x
    return b

def serve(c):
    global seen_id
    lock, over = threading.Lock(), time.time() + R.choice([2, 8, 20])
    def say(b):
        with lock: c.sendall(b)
    def chatter():
        try:
            time.sleep(.3)
            while time.time() < over:
                ty = R.choice(E)
                if ty == 0x108 and R.random() < .97: continue
                say(something(ty, 0)); time.sleep(R.choice([.002, .01, .05]))
            c.close()
        except (OSError, ValueError): pass
    try:
        say_hello = True
        while True:
            n = struct.unpack('>I', read(c, 4))[0]
            b = read(c, n)
            ty, txn = struct.unpack('>HI', b[:6])
            if ty == 0xa9 and b'invite' in b:
                m = re.search(rb'(?:chess|checkers|ships) (\w+) invite', b); seen_id = m.group(1).decode() if m else seen_id
            if ty == 1:
                fl = [u16(F[k]) + u32(len(v)) + v for k, v in (('F_USER_ID', u32(1)), ('F_PERMS', u32(R.choice([0x1fff, 0xffff, 3]))), ('F_NICK', b'Fuzz'), ('F_SERVER', text()[:90]), ('F_MOTD', text()), ('F_FLAGS', u32(R.choice([0, 0, 1, 3]))))]
                say(frame(0x8001, txn, fl))
                if say_hello: threading.Thread(target=chatter, daemon=True).start(); say_hello = False
            elif ty == 0x14:                       # joining a room mostly works, so that there are rooms to upset
                say(frame(0x8014, txn, [u16(F['F_ROOM_ID']) + u32(4) + b[12:16] if len(b) >= 16 else field('F_ROOM_ID'), field('F_NAME'), field('F_TEXT')] + [field('F_USER_ID') for _ in range(R.randint(0, 6))]))
            else:
                r = R.random()
                say(frame(0xffff, txn, [field('F_TEXT'), field('F_ERR_CODE' if 'F_ERR_CODE' in F else 'F_COUNT')]) if r < .15 else something(ty | 0x8000, txn) if r < .97 else something(R.choice(E), txn))
    except (OSError, ValueError, struct.error): pass
    finally:
        try: c.close()
        except OSError: pass

ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
ctx.load_cert_chain(sys.argv[2], sys.argv[3])
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(('127.0.0.1', int(sys.argv[1]))); s.listen(8)
def one(c):
    try: serve(ctx.wrap_socket(c, server_side=True))
    except (OSError, ssl.SSLError): pass
while True:
    threading.Thread(target=one, args=(s.accept()[0],), daemon=True).start()
