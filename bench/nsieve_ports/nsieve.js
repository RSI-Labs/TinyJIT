function nsieve(n) {
  const flags = new Uint8Array(n);
  let count = 0;
  for (let i = 2; i < n; i++) {
    if (flags[i] === 0) {
      count++;
      for (let j = i + i; j < n; j += i) {
        flags[j] = 1;
      }
    }
  }
  console.log(
    "Primes up to " + String(n).padStart(8) + " " + String(count).padStart(8)
  );
}

const n = process.argv.length > 2 ? Number.parseInt(process.argv[2], 10) : 4;
for (let i = 0; i < 3; i++) {
  nsieve(10000 << (n - i));
}
