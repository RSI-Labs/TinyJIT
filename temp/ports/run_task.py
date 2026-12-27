import random

path = "temp/state.txt"
for _ in range(100):
    r = random.randrange(1_000_000)
    s = f"{r}\n"
    with open(path, "w", encoding="utf-8") as f:
        f.write(s)
    with open(path, "r", encoding="utf-8") as f:
        back = f.read()
    if back != s:
        raise SystemExit(2)
print("ok 100")
