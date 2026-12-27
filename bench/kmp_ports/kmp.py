#!/usr/bin/env python3
import sys


def build_prefix(pat):
    m = len(pat)
    pi = [0] * m
    j = 0
    for i in range(1, m):
        c = pat[i]
        while j > 0 and c != pat[j]:
            j = pi[j - 1]
        if c == pat[j]:
            j += 1
        pi[i] = j
    return pi


def count_kmp(text, pat, pi):
    n = len(text)
    m = len(pat)
    if m == 0 or m > n:
        return 0
    j = 0
    hits = 0
    for i in range(n):
        c = text[i]
        while j > 0 and c != pat[j]:
            j = pi[j - 1]
        if c == pat[j]:
            j += 1
        if j == m:
            hits += 1
            j = pi[j - 1]
    return hits


def search_kmp(text, pat, pi):
    n = len(text)
    m = len(pat)
    if m == 0 or m > n:
        return -1
    j = 0
    for i in range(n):
        c = text[i]
        while j > 0 and c != pat[j]:
            j = pi[j - 1]
        if c == pat[j]:
            j += 1
        if j == m:
            return i - m + 1
    return -1


def main():
    args = sys.argv[1:]
    job = max(0, int(args[0])) if len(args) > 0 else 0
    repeats = max(0, int(args[1])) if len(args) > 1 else 8
    n = max(0, int(args[2])) if len(args) > 2 else 262144

    m = 16 + (job % 33)
    pat = bytearray(m)
    state = 1 + ((job * 104729 + 12345) % 1000002)
    for j in range(m):
        state = (state * 37 + 17) % 1000003
        pat[j] = 97 + (state % 4)

    text = bytearray(n)
    state = 1 + ((job * 7919 + 777) % 1000002)
    i = 0
    while i < n:
        f = 0
        while f < 97 and i < n:
            state = (state * 37 + 17) % 1000003
            text[i] = 97 + (state % 4)
            i += 1
            f += 1
        j = 0
        while j < m and i < n:
            text[i] = pat[j]
            i += 1
            j += 1

    pi = build_prefix(pat)
    hits = 0
    for _ in range(repeats):
        hits += count_kmp(text, pat, pi)
    first = search_kmp(text, pat, pi)
    print(f"{job} {hits} {first}")


if __name__ == "__main__":
    main()
