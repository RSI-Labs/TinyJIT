import hashlib
import sys


def mandel(cr, ci):
    zr = zi = tr = ti = 0.0
    for _ in range(50):
        zi = (zr + zr) * zi + ci
        zr = tr - ti + cr
        tr = zr * zr
        ti = zi * zi
        if tr + ti > 4.0:
            return 0
    return 1


def main():
    n = int(sys.argv[1]) if len(sys.argv) > 1 else 200
    size = (n + 7) // 8 * 8
    chunk = size // 8
    inv = 2.0 / size
    xloc = [i * inv - 1.5 for i in range(size)]
    pixels = bytearray(size * chunk)
    for y in range(size):
        ci = y * inv - 1.0
        offset = y * chunk
        for x in range(chunk):
            byte = 0
            base = x * 8
            for k in range(8):
                byte = (byte << 1) | mandel(xloc[base + k], ci)
            pixels[offset + x] = byte
    print("P4")
    print(size, size)
    print(hashlib.md5(pixels).hexdigest())


if __name__ == "__main__":
    main()
