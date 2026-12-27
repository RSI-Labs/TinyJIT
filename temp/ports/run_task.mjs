import fs from "node:fs";

const path = "temp/state.txt";
for (let i = 0; i < 100; i++) {
  const r = Math.floor(Math.random() * 1000000);
  const s = `${r}\n`;
  fs.writeFileSync(path, s);
  const back = fs.readFileSync(path, "utf8");
  if (back !== s) {
    throw new Error("read/write mismatch");
  }
}
console.log("ok 100");
