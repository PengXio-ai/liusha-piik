#!/usr/bin/env python3
"""PNG 调色板重编码器 —— 只依赖标准库。

二维码本质上是黑白两色加少量抗锯齿灰阶，但原始文件是 8bit RGB（每像素
3 字节）。改成调色板（每像素 1 字节）并提高 zlib 压缩级别，通常能省 75%
以上，而且是逐像素无损的（调色板里保留的就是原图用到的颜色）。

用 PNG 的 filter type 2（Up）会让二维码这种水平方向高度重复的图案再省一截。
"""
import struct
import sys
import zlib
from collections import Counter


def read_png(path):
    data = open(path, 'rb').read()
    pos = 8
    idat = bytearray()
    w = h = depth = ctype = None
    while pos < len(data):
        length = struct.unpack('>I', data[pos:pos + 4])[0]
        ctag = data[pos + 4:pos + 8]
        chunk = data[pos + 8:pos + 8 + length]
        if ctag == b'IHDR':
            w, h, depth, ctype, comp, filt, inter = struct.unpack('>IIBBBBB', chunk)
            if inter != 0:
                raise ValueError('interlaced PNG not supported')
            if depth != 8:
                raise ValueError(f'bit depth {depth} not supported')
        elif ctag == b'IDAT':
            idat += chunk
        elif ctag == b'IEND':
            break
        pos += 12 + length
    raw = zlib.decompress(bytes(idat))
    channels = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[ctype]
    stride = w * channels
    out = bytearray(w * h * channels)
    prev = bytearray(stride)
    p = 0
    for y in range(h):
        ft = raw[p]
        p += 1
        line = bytearray(raw[p:p + stride])
        p += stride
        if ft == 1:
            for i in range(channels, stride):
                line[i] = (line[i] + line[i - channels]) & 0xFF
        elif ft == 2:
            for i in range(stride):
                line[i] = (line[i] + prev[i]) & 0xFF
        elif ft == 3:
            for i in range(stride):
                a = line[i - channels] if i >= channels else 0
                line[i] = (line[i] + ((a + prev[i]) >> 1)) & 0xFF
        elif ft == 4:
            for i in range(stride):
                a = line[i - channels] if i >= channels else 0
                b = prev[i]
                c = prev[i - channels] if i >= channels else 0
                pa, pb, pc = abs(b - c), abs(a - c), abs(a + b - 2 * c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                line[i] = (line[i] + pr) & 0xFF
        elif ft != 0:
            raise ValueError(f'bad filter {ft}')
        out[y * stride:(y + 1) * stride] = line
        prev = line
    return w, h, channels, out


def quantize(w, h, channels, pixels):
    """把像素映射到调色板。颜色数 <= 256 时完全无损。"""
    counts = Counter()
    for i in range(0, len(pixels), channels):
        if channels == 1:
            counts[pixels[i]] += 1
        else:
            counts[bytes(pixels[i:i + channels])] += 1
    if len(counts) <= 256:
        palette = list(counts.keys())
        lossless = True
    else:
        # 超过 256 色：按出现频率取前 256，其余就近映射。
        palette = [c for c, _ in counts.most_common(256)]
        lossless = False
    index = {c: i for i, c in enumerate(palette)}
    if channels == 1:
        keys = [bytes([v]) for v in range(256)]
    else:
        keys = None
    out = bytearray(w * h)
    if lossless:
        if channels == 1:
            for i in range(w * h):
                out[i] = index[bytes([pixels[i]])]
        else:
            for i in range(w * h):
                out[i] = index[bytes(pixels[i * channels:(i + 1) * channels])]
    else:
        # 最近邻回退（只在真彩色图上有损失，本项目用不到）
        for i in range(w * h):
            px = bytes(pixels[i * channels:(i + 1) * channels])
            best, bd = 0, 1 << 30
            for j, c in enumerate(palette):
                d = sum((px[k] - c[k]) ** 2 for k in range(channels))
                if d < bd:
                    bd, best = d, j
            out[i] = best
    return palette, out, lossless


def filter_up(w, h, idx):
    """filter type 2 (Up) + filter 0 逐行取较优者，按行存。"""
    out = bytearray()
    prev = bytearray(w)
    for y in range(h):
        line = idx[y * w:(y + 1) * w]
        up = bytearray(w)
        cost_up = 0
        for i in range(w):
            v = (line[i] - prev[i]) & 0xFF
            up[i] = v
            cost_up += abs(v if v < 128 else v - 256)
        cost_none = sum(abs(v if v < 128 else v - 256) for v in line)
        if cost_up < cost_none:
            out.append(2)
            out += up
        else:
            out.append(0)
            out += line
        prev = line
    return bytes(out)


def write_png(path, w, h, palette, idx, channels):
    raw = filter_up(w, h, idx)
    def chunk(tag, payload):
        return (struct.pack('>I', len(payload)) + tag + payload
                + struct.pack('>I', zlib.crc32(tag + payload) & 0xFFFFFFFF))
    plte = bytearray()
    trns = bytearray()
    has_alpha = channels in (2, 4)
    for c in palette:
        if channels == 1:
            plte += bytes([c[0], c[0], c[0]])
            if has_alpha:
                pass
        else:
            plte += c[:3]
    out = b'\x89PNG\r\n\x1a\n'
    out += chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 3, 0, 0, 0))
    out += chunk(b'PLTE', bytes(plte))
    out += chunk(b'IDAT', zlib.compress(raw, 9))
    out += chunk(b'IEND', b'')
    open(path, 'wb').write(out)
    return len(out)


def main():
    src, dst = sys.argv[1], sys.argv[2]
    w, h, channels, pixels = read_png(src)
    if channels == 4:
        # RGBA 需要 tRNS，本脚本不做，直接跳过（图标单独处理）
        print(f'{src}: RGBA skipped')
        return 1
    palette, idx, lossless = quantize(w, h, channels, pixels)
    size = write_png(dst, w, h, palette, idx, channels)
    before = len(open(src, 'rb').read())
    verdict = 'lossless' if lossless else f'quantized to {len(palette)} colours'
    print(f'{src}: {before//1024}KB -> {size//1024}KB ({100*(before-size)//before}% smaller, {verdict}, {len(palette)} colours)')
    return 0


if __name__ == '__main__':
    sys.exit(main())