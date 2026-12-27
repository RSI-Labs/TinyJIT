// Scalar Mandelbrot + portable MD5 for Node.js / Bun / Deno / QuickJS.

const K = new Uint32Array([
  0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a,
  0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be,
  0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340,
  0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
  0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8,
  0x676f02d9, 0x8d2a4c8a, 0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c,
  0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa,
  0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
  0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92,
  0xffeff47d, 0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1,
  0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
]);
const S = new Uint8Array([
  7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
  5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
  4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
  6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
]);

function md5Hex(bytes) {
  const len = bytes.length;
  const total = ((len + 8 + 63) >>> 6) << 6;
  const msg = new Uint8Array(total);
  msg.set(bytes);
  msg[len] = 0x80;
  const bitsLo = (len * 8) >>> 0;
  const bitsHi = Math.floor((len * 8) / 0x100000000) >>> 0;
  msg[total - 8] = bitsLo & 255;
  msg[total - 7] = (bitsLo >>> 8) & 255;
  msg[total - 6] = (bitsLo >>> 16) & 255;
  msg[total - 5] = (bitsLo >>> 24) & 255;
  msg[total - 4] = bitsHi & 255;
  msg[total - 3] = (bitsHi >>> 8) & 255;
  msg[total - 2] = (bitsHi >>> 16) & 255;
  msg[total - 1] = (bitsHi >>> 24) & 255;
  let h0 = 0x67452301, h1 = 0xefcdab89, h2 = 0x98badcfe, h3 = 0x10325476;
  const m = new Uint32Array(16);
  for (let off = 0; off < total; off += 64) {
    for (let i = 0; i < 16; i++) {
      const p = off + i * 4;
      m[i] = (msg[p] | (msg[p + 1] << 8) | (msg[p + 2] << 16) |
              (msg[p + 3] << 24)) >>> 0;
    }
    let a = h0, b = h1, c = h2, d = h3;
    for (let i = 0; i < 64; i++) {
      let f, g;
      if (i < 16) {
        f = (b & c) | (~b & d);
        g = i;
      } else if (i < 32) {
        f = (d & b) | (~d & c);
        g = (5 * i + 1) & 15;
      } else if (i < 48) {
        f = b ^ c ^ d;
        g = (3 * i + 5) & 15;
      } else {
        f = c ^ (b | ~d);
        g = (7 * i) & 15;
      }
      const sum = (a + f + K[i] + m[g]) >>> 0;
      const rot = (sum << S[i]) | (sum >>> (32 - S[i]));
      const tmp = d;
      d = c;
      c = b;
      b = (b + rot) >>> 0;
      a = tmp;
    }
    h0 = (h0 + a) >>> 0;
    h1 = (h1 + b) >>> 0;
    h2 = (h2 + c) >>> 0;
    h3 = (h3 + d) >>> 0;
  }
  let out = "";
  for (const word of [h0, h1, h2, h3]) {
    for (let j = 0; j < 4; j++) {
      const byte = (word >>> (j * 8)) & 255;
      out += (byte < 16 ? "0" : "") + byte.toString(16);
    }
  }
  return out;
}

function mandel(cr, ci) {
  let zr = 0.0, zi = 0.0, tr = 0.0, ti = 0.0;
  for (let iter = 0; iter < 50; iter++) {
    zi = (zr + zr) * zi + ci;
    zr = tr - ti + cr;
    tr = zr * zr;
    ti = zi * zi;
    if (tr + ti > 4.0) return 0;
  }
  return 1;
}

const isQuickJS = typeof scriptArgs !== "undefined";
const argv = isQuickJS ? scriptArgs : process.argv;
const argIndex = isQuickJS ? 1 : 2;
const n = argv.length > argIndex ? Number.parseInt(argv[argIndex], 10) : 200;
const size = Math.floor((n + 7) / 8) * 8;
const chunk = size / 8;
const inv = 2.0 / size;
const xloc = new Float64Array(size);
for (let i = 0; i < size; i++) xloc[i] = i * inv - 1.5;
const pixels = new Uint8Array(size * chunk);
for (let y = 0; y < size; y++) {
  const ci = y * inv - 1.0;
  const offset = y * chunk;
  for (let x = 0; x < chunk; x++) {
    let byte = 0;
    const base = x * 8;
    for (let k = 0; k < 8; k++) {
      byte = byte * 2 + mandel(xloc[base + k], ci);
    }
    pixels[offset + x] = byte;
  }
}
console.log("P4\n" + size + " " + size);
console.log(md5Hex(pixels));
