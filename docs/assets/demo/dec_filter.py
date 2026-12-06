"""Stateful stream filter for pyte: applies DEC special graphics (ESC ( 0) by
translating drawn bytes to Unicode box drawing, drops ESC ( B/0 charset switches
and kitty APC blocks (image placements come from the raw timeline, not from pyte).
Incomplete escapes and UTF-8 sequences at chunk ends are carried to the next chunk."""
import re

DEC = {
    '`': '◆', 'a': '▒', 'f': '°', 'g': '±', 'j': '┘', 'k': '┐', 'l': '┌', 'm': '└',
    'n': '┼', 'o': '⎺', 'p': '⎻', 'q': '─', 'r': '⎼', 's': '⎽', 't': '├', 'u': '┤',
    'v': '┴', 'w': '┬', 'x': '│', '~': '·', '+': '→', ',': '←', '.': '↓', '-': '↑',
    'h': '␤', 'i': '␋', '0': '█', 'y': '≤', 'z': '≥', '{': 'π', '|': '≠', '}': '£',
}
APC = re.compile(rb'\x1b_G.*?\x1b\\', re.S)
CHARSET = re.compile(rb'\x1b[()][0B]')

class DecFilter:
    def __init__(self):
        self.g0 = 'B'
        self.carry = b''

    def _split_incomplete(self, data):
        # keep an unfinished ESC sequence or UTF-8 tail for the next chunk
        i = data.rfind(b'\x1b')
        tail = data[i:] if i != -1 else b''
        # X10 mouse report is ESC [ M + 3 bytes: complete once the bytes arrived
        if tail.startswith(b'\x1b[M') and len(tail) < 6:
            return data[:i], tail
        if i != -1 and not tail.startswith(b'\x1b[M') and not APC.search(tail) and b'\\' not in tail and len(tail) < 64:
            return data[:i], tail
        last = len(data)
        for k in range(1, min(4, len(data)) + 1):
            b = data[-k]
            if b & 0xC0 == 0x80:
                continue
            need = 2 if b & 0xE0 == 0xC0 else 3 if b & 0xF0 == 0xE0 else 4 if b & 0xF8 == 0xF0 else 1
            if need > k:
                return data[:-k], data[-k:]
            break
        return data, b''

    def feed(self, chunk):
        data = self.carry + chunk
        # an APC block that has started but not ended waits in carry, whole
        start = data.rfind(b'\x1b_G')
        if start != -1 and data.find(b'\x1b\\', start) == -1:
            self.carry = data[start:]
            data = data[:start]
        else:
            data, self.carry = self._split_incomplete(data)
        out = bytearray()
        pos = 0
        pieces = []
        for m in re.finditer(rb'\x1b_G.*?\x1b\\|\x1b[()][0B]|\x1b\[M...', data, re.S):
            pieces.append((data[pos:m.start()], None))
            pieces.append((b'', m.group(0)))
            pos = m.end()
        pieces.append((data[pos:], None))
        for text, esc in pieces:
            if esc is not None:
                if esc.startswith(b'\x1b_G') or esc.startswith(b'\x1b[M'):
                    continue  # kitty APC / X10 mouse report: not screen content
                self.g0 = esc[-1:].decode()
                continue
            if self.g0 == '0' and text:
                # translate printable text only; control and escape sequences pass through
                for part in re.split(rb'(\x1b\[[0-?]*[ -/]*[@-~]|\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)|\x1b[ -/]*[0-~]|[\x00-\x1f\x7f])', text):
                    if not part:
                        continue
                    if re.fullmatch(rb'\x1b\[[0-?]*[ -/]*[@-~]|\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)|\x1b[ -/]*[0-~]|[\x00-\x1f\x7f]', part):
                        out += part
                    else:
                        s = part.decode('utf-8', errors='replace')
                        out += ''.join(DEC.get(c, c) for c in s).encode('utf-8')
            else:
                out += text
        return bytes(out)

if __name__ == '__main__':
    f = DecFilter()
    print(f.feed(b'\x1b(0lqk\x1b(B ok').decode())
    f2 = DecFilter()
    a = f2.feed(b'\x1b(0lq'); b = f2.feed(b'k\x1b(B ok')
    print((a + b).decode())
    f3 = DecFilter()
    print(f3.feed(b'x\x1b_Ga=T;QUJD\x1b\\y').decode())
