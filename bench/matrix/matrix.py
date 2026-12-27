import sys

n = int(sys.argv[1]) if len(sys.argv) > 1 else 512
size = n * n
a = [0] * size
b = [0] * size
d = [0] * size
c = [0] * size
for i in range(size):
    a[i] = (i * 7 + 3) % 10
    b[i] = (i * 3 + 1) % 10

sum_add = 0
for i in range(size):
    v = a[i] + b[i]
    d[i] = v
    sum_add = (sum_add + v) % 1000003

sum_mul = 0
for r in range(n):
    for col in range(n):
        s = 0
        for k in range(n):
            s += a[r * n + k] * b[k * n + col]
        c[r * n + col] = s
        sum_mul = (sum_mul + s) % 1000003

print(sum_add, sum_mul)
