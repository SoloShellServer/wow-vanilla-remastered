# The 1.12 client's shader container (.bls): read, show, disassemble, and write back with one
# profile's code replaced.
#
#   py tools\bls.py dump <file.bls> [--hex N]          layout, one line per profile and permutation
#   py tools\bls.py dis <file.bls> [profile]           D3D9 disassembly (d3dcompiler_47.dll)
#   py tools\bls.py build <in.bls> <out.bls> <profile>=<code.bin> [...]   replaces the code of
#                                                       permutation 0 of these profiles
#
# Layout as read from the files (pixel shaders, magic "SPXG", version 0x10003; vertex shaders
# "SVXG" have 6 profile slots instead of 12):
#   +0  magic, +4 version, +8 permutation count
#   +12 one uint32 per profile slot: offset of the profile's data, 0 = none
#   per profile, per permutation:
#       uint32 number of constant entries, then that many entries of 144 bytes
#       uint32 number of sampler/parameter entries, then that many entries of 144 bytes
#       uint32 unknown, uint32 code size, code (D3D9 token stream, or text for the GL profiles)
#       padded to 4 bytes
# Pixel profiles: 0 ps_1_1, 1 ps_1_2, 2 ps_1_3, 3 ps_1_4, 4 ps_2_0, 5-11 the OpenGL ones.
import ctypes, os, struct, sys

PS_SLOTS, VS_SLOTS, ENTRY = 12, 6, 144
D3D_MAGIC = {0xFFFF0101: 'ps_1_1', 0xFFFF0102: 'ps_1_2', 0xFFFF0103: 'ps_1_3', 0xFFFF0104: 'ps_1_4',
             0xFFFF0200: 'ps_2_0', 0xFFFE0101: 'vs_1_1', 0xFFFE0200: 'vs_2_0'}


class Perm:
    def __init__(self, consts, params, unknown, code):
        self.consts, self.params, self.unknown, self.code = consts, params, unknown, code

    def names(self):
        return [e.split(b'\0', 1)[0].decode('latin1') for e in self.consts + self.params]

    def kind(self):
        if len(self.code) >= 4:
            return D3D_MAGIC.get(struct.unpack_from('<I', self.code, 0)[0], 'text/other')
        return 'empty'

    def pack(self):
        out = struct.pack('<I', len(self.consts)) + b''.join(self.consts)
        out += struct.pack('<I', len(self.params)) + b''.join(self.params)
        out += struct.pack('<II', self.unknown, len(self.code)) + self.code
        return out + b'\0' * ((-len(out)) % 4)


class Bls:
    def __init__(self, data):
        self.magic, self.version, self.nperm = struct.unpack_from('<4sII', data, 0)
        if self.magic not in (b'SPXG', b'SVXG') or self.version != 0x10003:
            raise ValueError('not a 1.12 .bls: %r %#x' % (self.magic, self.version))
        self.slots = PS_SLOTS if self.magic == b'SPXG' else VS_SLOTS
        self.offsets = list(struct.unpack_from('<%dI' % self.slots, data, 12))
        self.profiles = {}
        for slot, off in enumerate(self.offsets):
            if not off: continue
            perms, p = [], off
            for _ in range(self.nperm):
                n, = struct.unpack_from('<I', data, p); p += 4
                consts = [data[p + i * ENTRY:p + (i + 1) * ENTRY] for i in range(n)]; p += n * ENTRY
                n, = struct.unpack_from('<I', data, p); p += 4
                params = [data[p + i * ENTRY:p + (i + 1) * ENTRY] for i in range(n)]; p += n * ENTRY
                unknown, size = struct.unpack_from('<II', data, p); p += 8
                code = data[p:p + size]; p += size
                p += (-p) % 4
                perms.append(Perm(consts, params, unknown, code))
            self.profiles[slot] = perms
        self.source_size = len(data)

    def pack(self):
        head = 12 + 4 * self.slots
        body, offsets = b'', [0] * self.slots
        for slot in sorted(self.profiles):
            offsets[slot] = head + len(body)
            body += b''.join(p.pack() for p in self.profiles[slot])
        return struct.pack('<4sII', self.magic, self.version, self.nperm) + struct.pack('<%dI' % self.slots, *offsets) + body


def disassemble(code):
    d3dc = ctypes.WinDLL(r'C:\Windows\System32\d3dcompiler_47.dll')
    d3dc.D3DDisassemble.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_uint, ctypes.c_char_p, ctypes.POINTER(ctypes.c_void_p)]
    d3dc.D3DDisassemble.restype = ctypes.c_long
    out = ctypes.c_void_p()
    hr = d3dc.D3DDisassemble(code, len(code), 0, None, ctypes.byref(out))
    if hr != 0: return None
    vt = ctypes.cast(ctypes.cast(out, ctypes.POINTER(ctypes.c_void_p))[0], ctypes.POINTER(ctypes.c_void_p))
    getptr = ctypes.WINFUNCTYPE(ctypes.c_void_p, ctypes.c_void_p)(vt[3])
    getsize = ctypes.WINFUNCTYPE(ctypes.c_size_t, ctypes.c_void_p)(vt[4])
    return ctypes.string_at(getptr(out), getsize(out)).decode('ascii', 'replace')


def main():
    a = sys.argv[1:]
    if len(a) < 2: raise SystemExit(__doc__ or 'usage: see the head of this file')
    cmd, path = a[0], a[1]
    data = open(path, 'rb').read()
    b = Bls(data)
    if cmd == 'dump':
        same = b.pack() == data
        print('%s: %s, %d permutation(s), %d bytes, repack identical: %s' % (os.path.basename(path), b.magic.decode(), b.nperm, len(data), same))
        hexn = int(a[a.index('--hex') + 1]) if '--hex' in a else 0
        for slot in sorted(b.profiles):
            for i, p in enumerate(b.profiles[slot]):
                if i > 2 and i < b.nperm - 1: continue
                print('  profile %2d perm %d: %-10s code %5d bytes, unknown %#x, consts %d, params %d  %s' % (
                    slot, i, p.kind(), len(p.code), p.unknown, len(p.consts), len(p.params), p.names()))
                if hexn:
                    for e in (p.consts + p.params)[:hexn]:
                        print('      ' + e[:48].hex(' ') + ' ...  tail ' + e[128:].hex(' '))
    elif cmd == 'dis':
        want = int(a[2]) if len(a) > 2 else None
        for slot in sorted(b.profiles):
            if want is not None and slot != want: continue
            for i, p in enumerate(b.profiles[slot][:1]):
                text = disassemble(p.code) if p.kind() != 'text/other' else p.code.decode('latin1', 'replace')
                print('---- profile %d perm %d (%s, %d bytes)\n%s' % (slot, i, p.kind(), len(p.code), text))
    elif cmd == 'build':
        out = a[2]
        for pair in a[3:]:
            slot, src = pair.split('=', 1)
            code = open(src, 'rb').read()
            if len(code) % 4: raise SystemExit('code size not a multiple of 4: ' + src)
            b.profiles[int(slot)][0].code = code
        packed = b.pack()
        Bls(packed)  # must read back
        open(out, 'wb').write(packed)
        print('wrote %s, %d bytes' % (out, len(packed)))
    else:
        raise SystemExit('unknown command ' + cmd)


if __name__ == '__main__':
    main()
