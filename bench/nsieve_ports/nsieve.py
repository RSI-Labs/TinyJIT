import sys


def nsieve(m):
    flags = [True] * m
    count = 0
    for i in range(2, m):
        if flags[i]:
            count += 1
            for j in range(i + i, m, i):
                flags[j] = False
    print("Primes up to %8d %8d" % (m, count))


n = int(sys.argv[1]) if len(sys.argv) > 1 else 4
for i in range(3):
    nsieve(10000 << (n - i))
