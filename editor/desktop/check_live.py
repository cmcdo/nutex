"""Exercise the desktop editor's private WebSocket with a real NuTeX process."""
import base64
import os
from pathlib import Path
import socket
import struct
import sys
from urllib.parse import urlsplit

url = urlsplit(sys.argv[1])
sock = socket.create_connection((url.hostname, url.port), timeout=10)
key = base64.b64encode(os.urandom(16)).decode()
sock.sendall((f'GET {url.path}nudge HTTP/1.1\r\nHost: {url.netloc}\r\n'
              f'Origin: http://{url.netloc}\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n'
              f'Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n').encode())
stream = sock.makefile('rb')
assert stream.readline().startswith(b'HTTP/1.1 101 ')
while True:
    line = stream.readline()
    assert line
    if line == b'\r\n':
        break


def send(text):
    data = text.encode()
    mask = os.urandom(4)
    header = bytes([0x81, 128 + len(data)]) if len(data) < 126 else struct.pack('!BBH', 0x81, 254, len(data))
    sock.sendall(header + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))


def receive():
    kind, size = stream.read(2)
    assert kind == 0x82
    if size == 126:
        size = int.from_bytes(stream.read(2), 'big')
    elif size == 127:
        size = int.from_bytes(stream.read(8), 'big')
    assert 0 < size < 10_000_000
    return stream.read(size)


def finish():
    frames = []
    while True:
        frame = receive()
        if frame[:1] in (b'K', b'R', b'E'):
            return frames, frame
        frames.append(frame)


header = '1 1 420 0\n'
send(header + 'Early page.')
frames, status = finish()
assert status.startswith(b'K'), status
assert any(f[13:17] == b'NUGP' for f in frames)
good = Path('main.pdf').read_bytes()
send(header + r'Failed edit.\newpage\undefinedXYZ')
_, status = finish()
assert status.startswith(b'E') and Path('main.pdf').read_bytes() == good

# Interrupt after seeing the page, before a deliberately long second page ends.
send(header + r'Interruption.\newpage\newcount\loopcount\loop\advance\loopcount by1\ifnum\loopcount<50000000\repeat')
page = receive()
while page.startswith(b'F'):
    page = receive()
assert page.startswith(b'G')
send('!')
_, status = finish()
assert status == b'EInterrupted', status
assert Path('main.pdf').read_bytes() == good
send(header + 'Recovered.')
frames, status = finish()
assert status.startswith(b'K') and any(f.startswith(b'G') for f in frames)


# A literal forces a one-page PDF. Apply a row patch, then compare the result
# against an independent full-page raster of the same visible content.
def raster(text, base=0):
    send(f'1 1 420 {base}\n' + r'\pdfliteral{q Q}' + text)
    frames, status = finish()
    assert status.startswith(b'K'), status
    page = next(f for f in frames if f.startswith(b'P'))
    serial, width, height, first, end = struct.unpack_from('<5I', page, 9)
    assert len(page) == 29 + width * (end - first) * 4
    return serial, first * width * 4, end * width * 4, page[29:]


base, _, _, original = raster('First.')
_, begin, end, patch = raster('Second.', base)
assert 0 < begin < end < len(original)
raster('Third.')
_, _, _, complete = raster('Second.')
assert original[:begin] + patch + original[end:] == complete

# The PDF pane is still at page 1. The edited chapter line is on page 50.
# Both its page and the following changed page must arrive before commit.
lead = ''.join(f'Page {i}.\\newpage\n' for i in range(1, 50))
send(header + lead + 'Initial.\\newpage\nLast.')
_, status = finish()
assert status.startswith(b'K'), status
send('1 1 420 0 50 3\n' + lead + 'Edited.\\newpage\nFollowing.')
frames, status = finish()
assert status.startswith(b'K'), status
updates = [(f[:1], struct.unpack_from('<I', f, 5)[0]) for f in frames if f[:1] != b'F']
assert updates[:3] == [(b'S', 50), (b'G', 50), (b'G', 51)], updates

# A forced break on the preceding line moves the same source location.
# The second sync corrects the estimate once the new document commits.
shifted = lead.rstrip('\n') + ' Inserted.\\newpage\n'
send('1 1 420 0 50 3\n' + shifted + 'Edited.\\newpage\nFollowing.')
frames, status = finish()
assert status.startswith(b'K'), status
pages = [struct.unpack_from('<I', f, 5)[0] for f in frames if f.startswith(b'S')]
assert pages == [50, 51], pages
