import os

plat = os.uname().sysname.lower()
if plat == "darwin":
    plat = "macos"
_pid = os.getpid()
data = open("/etc/hosts", "rb").read()
n = len(data)
print(plat)
print(os.getcwd())
print(n, data[0], data[n // 2], data[n - 1])
