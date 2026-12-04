# Builds a PC TXD with known pixels in several formats, for tools/test/txd_test.cpp.
import struct, sys
def chunk(t, body): return struct.pack('<III', t, len(body), 0x1803FFFF) + body
def native(platform, name, rformat, d3dfmt, w, h, flags, data, palette=b''):
    s = struct.pack('<II', platform, 0x1102) + name.encode().ljust(32, b'\0') + b'\0' * 32
    s += struct.pack('<IIHHBBBB', rformat, d3dfmt, w, h, 32, 1, 4, flags) + palette + struct.pack('<I', len(data)) + data
    return chunk(0x15, chunk(1, s) + chunk(3, b''))
texs = []
# 2x1 8888 (D3D9): pixel0 = red (B G R A in memory), pixel1 = semi-transparent green
texs.append(native(9, 'tex8888', 0x0500, 21, 2, 1, 1, bytes([0,0,255,255, 0,255,0,128])))
# 4x4 DXT1 (D3D9): c0 = pure red 565 (0xF800), c1 = pure blue (0x001F), indices all 0 except pixel 15 = 1
texs.append(native(9, 'texdxt1', 0x0200, 0x31545844, 4, 4, 8, struct.pack('<HHI', 0xF800, 0x001F, 1 << 30)))
# 4x4 DXT5 (D3D8, compression 5): alpha0=255 alpha1=0, all alpha idx 1 (=0); colors c0 = white
texs.append(native(8, 'texdxt5', 0x0300, 0, 4, 4, 5, bytes([255, 0]) + (0x249249249249).to_bytes(6, 'little') + struct.pack('<HHI', 0xFFFF, 0, 0)))
# 2x1 PAL8: palette[1] = (10,20,30,40)
pal = bytearray(1024); pal[4:8] = bytes([10, 20, 30, 40])
texs.append(native(9, 'texpal8', 0x2500, 41, 2, 1, 0, bytes([1, 0]), bytes(pal)))
# 1x1 565 plain
texs.append(native(8, 'tex565', 0x0200, 0, 1, 1, 0, struct.pack('<H', 0x07E0)))
# PS2-platform texture: must be skipped
texs.append(native(6, 'texps2', 0x0500, 0, 1, 1, 0, b'\0' * 4))
body = chunk(1, struct.pack('<HH', len(texs), 0)) + b''.join(texs) + chunk(3, b'')
open(sys.argv[1], 'wb').write(chunk(0x16, body))
