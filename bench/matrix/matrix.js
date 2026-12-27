const n = +(process.argv[2] || 512);
const size = n * n;
const a = new Int32Array(size);
const b = new Int32Array(size);
const d = new Int32Array(size);
const c = new Int32Array(size);
for (let i = 0; i < size; i++) {
  a[i] = (i * 7 + 3) % 10;
  b[i] = (i * 3 + 1) % 10;
}
let sumAdd = 0;
for (let i = 0; i < size; i++) {
  const v = a[i] + b[i];
  d[i] = v;
  sumAdd = (sumAdd + v) % 1000003;
}
let sumMul = 0;
for (let r = 0; r < n; r++) {
  for (let col = 0; col < n; col++) {
    let s = 0;
    for (let k = 0; k < n; k++) {
      s += a[r * n + k] * b[k * n + col];
    }
    c[r * n + col] = s;
    sumMul = (sumMul + s) % 1000003;
  }
}
console.log(sumAdd, sumMul);
