// PLB nsieve algorithm adapted for QuickJS (`scriptArgs[1]` is the input).

function nsieve(n) {
  const flags = new Uint8Array(n);
  let count = 0;
  for (let i = 2; i < n; i++) {
    if (flags[i] === 0) {
      count += 1;
      for (let j = i << 1; j < n; j += i) {
        flags[j] = 1;
      }
    }
  }
  const ns = String(n).padStart(8);
  const cs = String(count).padStart(8);
  console.log(`Primes up to ${ns} ${cs}`);
}

const n = scriptArgs[1] ? Number.parseInt(scriptArgs[1], 10) : 4;
for (let i = 0; i < 3; i++) {
  nsieve(10000 << (n - i));
}
