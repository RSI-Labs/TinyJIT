import * as std from "std";

const path = "temp/state.txt";
for (let i = 0; i < 100; i++) {
  const r = Math.floor(Math.random() * 1000000);
  const s = `${r}\n`;
  const f = std.open(path, "w");
  if (!f) throw new Error("open failed");
  f.puts(s);
  f.close();
  const back = std.loadFile(path);
  if (back !== s) {
    throw new Error("read/write mismatch");
  }
}
console.log("ok 100");
