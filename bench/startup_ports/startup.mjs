import fs from "node:fs";

const osName = process.platform === "darwin" ? "macos" : process.platform;
const cwd = process.cwd();
const pid = process.pid;
if (pid <= 0) throw new Error("bad pid");
const data = fs.readFileSync("/etc/hosts");
const n = data.length;
console.log(osName);
console.log(cwd);
console.log(n, data[0], data[Math.floor(n / 2)], data[n - 1]);
