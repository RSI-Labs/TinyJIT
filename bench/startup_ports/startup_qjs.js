import * as std from "std";
import * as os from "os";

let plat = os.platform;
if (plat === "darwin") plat = "macos";
else if (plat === "linux") plat = "linux";
let cwd = os.getcwd();
if (Array.isArray(cwd)) cwd = cwd[0];
const pid = os.getpid();
if (pid <= 0) throw new Error("bad pid");
const data = std.loadFile("/etc/hosts");
const n = data.length;
console.log(plat);
console.log(cwd);
console.log(n, data.charCodeAt(0), data.charCodeAt(Math.floor(n / 2)),
            data.charCodeAt(n - 1));
