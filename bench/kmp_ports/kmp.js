// Standalone KMP port for Node.js and Bun.
const args = process.argv.slice(2);
const job = Math.max(0, args.length > 0 ? Number(args[0]) : 0);
const repeats = Math.max(0, args.length > 1 ? Number(args[1]) : 8);
const n = Math.max(0, args.length > 2 ? Number(args[2]) : 262144);

function nextByte(state) {
  state = (state * 37 + 17) % 1000003;
  return [state, 97 + (state % 4)];
}

function buildPrefix(pat) {
  const m = pat.length;
  const pi = new Int32Array(m);
  let j = 0;
  for (let i = 1; i < m; i++) {
    const c = pat[i];
    while (j > 0 && c !== pat[j]) {
      j = pi[j - 1];
    }
    if (c === pat[j]) {
      j++;
    }
    pi[i] = j;
  }
  return pi;
}

function countKmp(text, pat, pi) {
  const n = text.length;
  const m = pat.length;
  if (m === 0 || m > n) {
    return 0;
  }
  let j = 0;
  let hits = 0;
  for (let i = 0; i < n; i++) {
    const c = text[i];
    while (j > 0 && c !== pat[j]) {
      j = pi[j - 1];
    }
    if (c === pat[j]) {
      j++;
    }
    if (j === m) {
      hits++;
      j = pi[j - 1];
    }
  }
  return hits;
}

function searchKmp(text, pat, pi) {
  const n = text.length;
  const m = pat.length;
  if (m === 0 || m > n) {
    return -1;
  }
  let j = 0;
  for (let i = 0; i < n; i++) {
    const c = text[i];
    while (j > 0 && c !== pat[j]) {
      j = pi[j - 1];
    }
    if (c === pat[j]) {
      j++;
    }
    if (j === m) {
      return i - m + 1;
    }
  }
  return -1;
}

const m = 16 + (job % 33);
const pat = new Uint8Array(m);
let pstate = 1 + ((job * 104729 + 12345) % 1000002);
for (let j = 0; j < m; j++) {
  const r = nextByte(pstate);
  pstate = r[0];
  pat[j] = r[1];
}

const text = new Uint8Array(n);
let state = 1 + ((job * 7919 + 777) % 1000002);
let i = 0;
while (i < n) {
  let f = 0;
  while (f < 97 && i < n) {
    state = (state * 37 + 17) % 1000003;
    text[i++] = 97 + (state % 4);
    f++;
  }
  let j = 0;
  while (j < m && i < n) {
    text[i++] = pat[j++];
  }
}

const pi = buildPrefix(pat);
let hits = 0;
for (let r = 0; r < repeats; r++) {
  hits += countKmp(text, pat, pi);
}
const first = searchKmp(text, pat, pi);
console.log(job, hits, first);
