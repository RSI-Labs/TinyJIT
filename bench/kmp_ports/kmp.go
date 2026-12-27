package main

import (
	"fmt"
	"os"
	"strconv"
)

func nextByte(state *uint64) byte {
	*state = (*state*37 + 17) % 1000003
	return byte(97 + (*state % 4))
}

func buildPrefix(pat []byte) []int {
	m := len(pat)
	pi := make([]int, m)
	j := 0
	for i := 1; i < m; i++ {
		c := pat[i]
		for j > 0 && c != pat[j] {
			j = pi[j-1]
		}
		if c == pat[j] {
			j++
		}
		pi[i] = j
	}
	return pi
}

func countKMP(text, pat []byte, pi []int) uint64 {
	n := len(text)
	m := len(pat)
	if m == 0 || m > n {
		return 0
	}
	j := 0
	var hits uint64
	for i := 0; i < n; i++ {
		c := text[i]
		for j > 0 && c != pat[j] {
			j = pi[j-1]
		}
		if c == pat[j] {
			j++
		}
		if j == m {
			hits++
			j = pi[j-1]
		}
	}
	return hits
}

func searchKMP(text, pat []byte, pi []int) int {
	n := len(text)
	m := len(pat)
	if m == 0 || m > n {
		return -1
	}
	j := 0
	for i := 0; i < n; i++ {
		c := text[i]
		for j > 0 && c != pat[j] {
			j = pi[j-1]
		}
		if c == pat[j] {
			j++
		}
		if j == m {
			return i - m + 1
		}
	}
	return -1
}

func argInt(args []string, idx int, def int64) int64 {
	if idx < len(args) {
		if v, err := strconv.ParseInt(args[idx], 10, 64); err == nil {
			return v
		}
	}
	return def
}

func main() {
	args := os.Args[1:]
	job := argInt(args, 0, 0)
	if job < 0 {
		job = 0
	}
	repeats := argInt(args, 1, 8)
	if repeats < 0 {
		repeats = 0
	}
	n := argInt(args, 2, 262144)
	if n < 0 {
		n = 0
	}
	m := 16 + int(job%33)
	pat := make([]byte, m)
	pstate := uint64(1 + ((job*104729 + 12345) % 1000002))
	for j := 0; j < m; j++ {
		pat[j] = nextByte(&pstate)
	}
	text := make([]byte, int(n))
	state := uint64(1 + ((job*7919 + 777) % 1000002))
	i := 0
	for i < int(n) {
		f := 0
		for f < 97 && i < int(n) {
			text[i] = nextByte(&state)
			i++
			f++
		}
		j := 0
		for j < m && i < int(n) {
			text[i] = pat[j]
			i++
			j++
		}
	}
	pi := buildPrefix(pat)
	var hits uint64
	for r := int64(0); r < repeats; r++ {
		hits += countKMP(text, pat, pi)
	}
	first := searchKMP(text, pat, pi)
	fmt.Printf("%d %d %d\n", job, hits, first)
}
