// PLB knucleotide benchmark in JavaScript for Node, Bun and QuickJS.
// QuickJS: qjs --std bench/knucleotide.js <input>
// Node/Bun: node/bun bench/knucleotide.js <input>

function readInput(path) {
  if (typeof std !== "undefined" && typeof std.loadFile === "function") {
    return std.loadFile(path);
  }
  return require("fs").readFileSync(path, "utf8");
}

function countOverlap(s, pat) {
  let count = 0;
  let pos = 0;
  while ((pos = s.indexOf(pat, pos)) !== -1) {
    count++;
    pos++;
  }
  return count;
}

function fmtPct(count, total) {
  const scaled = Math.floor((2 * count * 100000 + total) / (2 * total));
  const whole = Math.floor(scaled / 1000);
  const frac = String(scaled % 1000).padStart(3, "0");
  return `${whole}.${frac}`;
}

function printSorted(rows, total) {
  rows.sort((a, b) => (b.count - a.count) || (a.name < b.name ? -1 : 1));
  for (const row of rows) {
    console.log(`${row.name} ${fmtPct(row.count, total)}`);
  }
  console.log("");
}

function main() {
  let file = "25000_in";
  if (typeof scriptArgs !== "undefined") {
    if (scriptArgs[1]) file = scriptArgs[1];
  } else if (typeof process !== "undefined" && process.argv[2]) {
    file = process.argv[2];
  }

  const text = readInput(file);
  const hpos = text.indexOf(">THREE");
  if (hpos < 0) throw new Error(">THREE not found");
  const nl = text.indexOf("\n", hpos);
  const seqStart = nl + 1;
  const nextHeader = text.indexOf("\n>", seqStart);
  const raw = nextHeader >= 0
    ? text.slice(seqStart, nextHeader)
    : text.slice(seqStart);
  const seq = raw.replace(/[\r\n]/g, "").toLowerCase();

  const mono = ["A", "C", "T", "G"];
  const monoRows = mono.map((name) => ({
    name,
    count: countOverlap(seq, name.toLowerCase()),
  }));
  printSorted(monoRows, seq.length);

  const di = [
    "AA", "AC", "AT", "AG",
    "CA", "CC", "CT", "CG",
    "TA", "TC", "TT", "TG",
    "GA", "GC", "GT", "GG",
  ];
  const diRows = di.map((name) => ({
    name,
    count: countOverlap(seq, name.toLowerCase()),
  }));
  printSorted(diRows, seq.length - 1);

  const patterns = [
    "GGT", "GGTA", "GGTATT", "GGTATTTTAATT", "GGTATTTTAATTTATAGT",
  ];
  for (const pat of patterns) {
    console.log(`${countOverlap(seq, pat.toLowerCase())}\t${pat}`);
  }
}

main();
