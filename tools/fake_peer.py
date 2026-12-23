#!/usr/bin/env python3
"""A stand-in for the other console, to test NSA's console to console transfer (protocol 8,
see docs/PLAN.md, "Console to console") against Azahar or a console, with no second console.

  fake_peer.py send HOST FILE        send a file to NSA's Receive (HOST: 127.0.0.1 for Azahar)
  fake_peer.py title HOST MB         send a made-up title package of about MB megabytes
  fake_peer.py folder HOST DIR       send a folder (its files and subfolders) as a folder transfer
  fake_peer.py batch HOST N MB [I]   send N made-up titles as one batch (issue #53), asked once; with I, title I
                                     is cut at --drop (default 0.5) and sent again; --no-end leaves out the end;
                                     --cias DIR: CIAs to send for the titles the receiver wants in order (the
                                     n-th file for the n-th title; a DEBUG receiver takes /nsa/batch-free.txt,
                                     a byte count, as its free space)
  --origin PATH                      with send or folder: the path it "had" on the sender's SD card
  fake_peer.py receive               be the receiver: answers probes and takes one transfer
                                     (list 127.0.0.1 in /nsa/peers.txt of the sender)

NSA asks its user first (Allow, then Install/Save): press the buttons yourself, or with the FTP
server's `SITE PRESS A` (curl -Q "SITE PRESS A" ftp://HOST:5021/). `--drop 0.6` cuts the
transfer at 60 % to try the resume; run it again to see it go on. Prints what it learns.
"""
import hashlib, os, socket, struct, sys, threading, time, zlib

CHUNK = 256 * 1024
PORT = 5002
PROTOCOL = 9   # TRANSFER_PROTOCOL in source/fbi/transfer.c: NSA refuses any other.


def hello(name, size, check, kind, head, origin=b'', batch=0, index=0):
    return (b'NSAT' + struct.pack('>I', PROTOCOL) + b'fake peer'.ljust(32, b'\0') + name.ljust(256, b'\0')
            + struct.pack('>IIIII', size >> 32, size & 0xFFFFFFFF, check, kind, head) + origin.ljust(512, b'\0')
            + struct.pack('>II', batch, index))


HELLO_SIZE = len(hello(b'', 0, 0, 0, 0))   # 836 bytes (protocol 9)


def package(mb, title=0x0004000000123456):
    contents = [os.urandom(int(mb * 700 * 1024) + 13), os.urandom(int(mb * 300 * 1024))]
    head = b'NSAP' + struct.pack('>IQIIII', 1, title, 1, 0, 0, len(contents))
    for i, c in enumerate(contents):
        head += struct.pack('>IHHQ', i, i, 1, len(c))
    return head, contents


def manifest(entries):
    """entries: (is_dir, path, size). The folder's list, as foldermanifest.h says."""
    out = b'NSAF' + struct.pack('>I', len(entries))
    for is_dir, path, size in entries:
        raw = path.encode()
        out += struct.pack('>BH', 0 if is_dir else 1, len(raw)) + raw + struct.pack('>Q', 0 if is_dir else size)
    return out


def folder_package(items):
    """items: (path, bytes) for a file, (path, None) for a folder. Returns what send() needs:
    payload, segments, head and check."""
    head = manifest([(data is None, path, len(data or b'')) for path, data in items])
    files = [data for _, data in items if data is not None]
    return head + b''.join(files), [len(head)] + [len(f) for f in files], len(head), zlib.crc32(head[:4096])


def folder_items(root):
    items = []
    for base, dirs, names in os.walk(root):
        rel = os.path.relpath(base, root).replace(os.sep, '/')
        prefix = '' if rel == '.' else rel + '/'
        for d in sorted(dirs):
            items.append((prefix + d, None))
        for n in sorted(names):
            with open(os.path.join(base, n), 'rb') as f:
                items.append((prefix + n, f.read()))
    return items


def chunks(segments, start, keep_first):
    out, base = [], 0
    for i, n in enumerate(segments):
        frm = 0 if base > start or (keep_first and i == 0) else max(0, start - base)
        out += [(base + o, min(CHUNK, n - o)) for o in range(frm, n, CHUNK)]
        base += n
    return out


def send(host, payload, segments, name, check, kind, head, drop, origin=b'', batch=0, index=0):
    """Returns the final answer byte (1 whole, 0 failed, 2 cancelled), None when refused or cut."""
    control = socket.create_connection((host, PORT), timeout=10)
    control.sendall(hello(name, len(payload), check, kind, head, origin, batch, index))
    if kind == 2:
        control.sendall(payload[:head])   # A folder's manifest follows the hello.
    control.settimeout(600)  # until the user of the receiver has answered (or it has installed the last one)
    answer = b''
    while len(answer) < 13:
        part = control.recv(13 - len(answer))
        if not part:
            raise ConnectionError('the receiver closed the connection')
        answer += part
    status, start, session = struct.unpack('>BQI', answer)
    print('answer', status, 'from byte', start)
    if status != 1:
        return None
    todo = chunks(segments, start, kind != 0 and start > 0)
    limit = int(len(todo) * drop) if drop else len(todo)
    lock, nxt = threading.Lock(), [0]

    def worker(i):
        s = control
        if i:
            s = socket.create_connection((host, PORT), timeout=10)
            s.sendall(b'NSAD' + struct.pack('>I', session))
        while True:
            with lock:
                k = nxt[0]
                nxt[0] += 1
            if k >= limit:
                break
            off, n = todo[k]
            s.sendall(struct.pack('>QI', off, n) + payload[off:off + n])
        if drop:
            s.close()
            return
        s.sendall(struct.pack('>QI', 0xFFFFFFFFFFFFFFFF, 0))
        if i:  # an extra connection is closed only after the receiver says it has everything
            s.settimeout(30)
            s.recv(1)
            s.close()

    threads = [threading.Thread(target=worker, args=(i,)) for i in range(4)]
    began = time.time()
    [t.start() for t in threads]
    [t.join() for t in threads]
    if not drop:
        control.settimeout(300)
        final = control.recv(1)
        print('final answer', final, '(1 whole, 0 failed, 2 cancelled)', 'in %.1f s' % (time.time() - began))
        return final[0] if final else None
    return None


def batch_send(host, count, mb, drop_index=None, drop=0.0, skip_end=False, cias=None):
    """A batch of `count` made-up titles (issue #53): the list, one answer for all and how each is to come, each title
    quoting the batch's number, then the end. `drop_index` cuts that title at `drop` once and sends it again (the
    resume). A title the receiver wants in order (installed as it arrives) is sent as the CIA files of `cias` (a folder:
    the n-th file for the n-th title, e.g. CIAs a batch saved before); without them it is left out."""
    cia_files = sorted(os.path.join(cias, n) for n in os.listdir(cias) if n.lower().endswith('.cia')) if cias else []
    titles = []
    for i in range(count):
        title = 0x0004000000124000 + (i << 8)   # The low byte 0: an SD title (some others look like system ones).
        head, contents = package(mb, title)
        titles.append((b'Fake %d [%016X] v1.cia' % (i, title), head, contents, title))
    listing = b'NSAB' + struct.pack('>I', count)
    total = 0
    for name, head, contents, title in titles:
        size = len(head) + sum(len(c) for c in contents)
        total += size
        listing += struct.pack('>QQII', size, title, 1, 0) + name.ljust(256, b'\0')
    control = socket.create_connection((host, PORT), timeout=10)
    control.sendall(hello(b'%d titles' % count, total, zlib.crc32(listing[:4096]) & 0xFFFFFFFF, 3, len(listing)) + listing)
    control.settimeout(600)
    answer = b''
    while len(answer) < 13 + count:
        part = control.recv(13 + count - len(answer))
        if not part:
            break
        answer += part
    if len(answer) < 13:
        raise ConnectionError('the receiver closed the connection')
    status, _, batch = struct.unpack('>BQI', answer[:13])
    ways = list(answer[13:])
    control.close()
    print('batch answer', status, 'number %08X' % batch, 'ways', ways, '(0 skip, 1 package, 2 in order)')
    if status != 1:
        return
    for i, (name, head, contents, title) in enumerate(titles):
        if ways[i] == 0:
            print('title', i, 'skipped by the receiver')
            continue
        if ways[i] == 2:
            if i >= len(cia_files):
                print('title', i, 'wanted in order: no CIA for it (--cias), left out')
                continue
            payload = open(cia_files[i], 'rb').read()
            segments, kind, head_size, check = [len(payload)], 5, 0, 0
        else:
            payload = head + b''.join(contents)
            segments, kind, head_size = [len(head)] + [len(c) for c in contents], 1, len(head)
            check = zlib.crc32(head[:4096]) & 0xFFFFFFFF
        if i == drop_index:
            print('title', i, 'cut at', drop)
            send(host, payload, segments, name, check, kind, head_size, drop, batch=batch, index=i)
            time.sleep(3)
        print('title', i, 'final', send(host, payload, segments, name, check, kind, head_size, 0, batch=batch, index=i))
    if not skip_end:
        end = socket.create_connection((host, PORT), timeout=600)
        end.sendall(hello(b'end', 0, 0, 4, 0, b'', batch, 0))
        end.settimeout(600)
        print('end closed by the receiver:', end.recv(1) == b'')


def receive():
    probes = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    probes.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    probes.bind(('0.0.0.0', 5001))
    server = socket.socket()
    server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    server.bind(('0.0.0.0', PORT))
    server.listen(8)

    def answer_probes():
        while True:
            data, addr = probes.recvfrom(100)
            if data == b'NSA?':
                probes.sendto(b'NSA!' + b'fake receiver'.ljust(32, b'\0'), addr)
    threading.Thread(target=answer_probes, daemon=True).start()

    control, _ = server.accept()
    raw = b''
    while len(raw) < HELLO_SIZE:
        raw += control.recv(HELLO_SIZE - len(raw))
    size = (struct.unpack('>I', raw[296:300])[0] << 32) | struct.unpack('>I', raw[300:304])[0]
    print('hello:', raw[40:296].rstrip(b'\0'), size, 'bytes, kind', struct.unpack('>I', raw[308:312])[0])
    if struct.unpack('>I', raw[308:312])[0] == 2:   # A folder: its manifest follows the hello (and comes in the payload too).
        left = struct.unpack('>I', raw[312:316])[0]
        while left > 0:
            left -= len(control.recv(left))
    session = 0x1234ABCD
    control.sendall(struct.pack('>BQI', 1, 0, session))
    buf, got, lock = bytearray(size), [0], threading.Lock()

    def reader(sock, first):
        if not first:
            sock.recv(8)
        while True:
            rec = b''
            while len(rec) < 12:
                part = sock.recv(12 - len(rec))
                if not part:
                    return
                rec += part
            off, n = struct.unpack('>QI', rec)
            if off == 0xFFFFFFFFFFFFFFFF:
                if not first:
                    sock.sendall(b'\x01')
                    time.sleep(0.3)
                return
            data = b''
            while len(data) < n:
                data += sock.recv(n - len(data))
            buf[off:off + n] = data
            with lock:
                got[0] += n

    threading.Thread(target=reader, args=(control, True), daemon=True).start()

    def accept_extras():
        server.settimeout(10)
        try:
            while True:
                extra, _ = server.accept()
                threading.Thread(target=reader, args=(extra, False), daemon=True).start()
        except OSError:
            pass
    threading.Thread(target=accept_extras, daemon=True).start()
    began = time.time()
    while got[0] < size and time.time() - began < 600:
        time.sleep(0.1)
    time.sleep(1)
    print('got', got[0], 'of', size, 'sha256', hashlib.sha256(bytes(buf)).hexdigest())
    control.sendall(b'\x01')
    time.sleep(2)


def main():
    args = sys.argv[1:]
    drop = 0.0
    origin = b''
    if '--origin' in args:
        i = args.index('--origin')
        origin = args[i + 1].encode()
        del args[i:i + 2]
    if '--drop' in args:
        i = args.index('--drop')
        drop = float(args[i + 1])
        del args[i:i + 2]
    cias = None
    if '--cias' in args:
        i = args.index('--cias')
        cias = args[i + 1]
        del args[i:i + 2]
    no_end = '--no-end' in args
    args = [a for a in args if a != '--no-end']
    if not args:
        print(__doc__)
        return
    if args[0] == 'receive':
        receive()
    elif args[0] == 'send':
        data = open(args[2], 'rb').read()
        send(args[1], data, [len(data)], os.path.basename(args[2]).encode(), zlib.crc32(data[:4096]) & 0xFFFFFFFF, 0, 0, drop, origin)
    elif args[0] == 'title':
        head, contents = package(float(args[2]))
        payload = head + b''.join(contents)
        send(args[1], payload, [len(head)] + [len(c) for c in contents], b'Fake [0004000000123456] v1.cia',
             zlib.crc32(head[:4096]) & 0xFFFFFFFF, 1, len(head), drop)
    elif args[0] == 'batch':
        drop_index = int(args[4]) if len(args) > 4 else None
        batch_send(args[1], int(args[2]), float(args[3]), drop_index, drop or 0.5, no_end, cias)
    elif args[0] == 'folder':
        payload, segments, head, check = folder_package(folder_items(args[2]))
        send(args[1], payload, segments, os.path.basename(os.path.abspath(args[2])).encode(), check & 0xFFFFFFFF, 2, head, drop, origin)
    else:
        print(__doc__)


if __name__ == '__main__':
    main()
