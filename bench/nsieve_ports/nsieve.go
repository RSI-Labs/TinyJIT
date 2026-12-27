package main

import (
	"fmt"
	"os"
	"strconv"
)

func nsieve(m int) {
	flags := make([]bool, m)
	count := 0
	for i := 2; i < m; i++ {
		if !flags[i] {
			count++
			for j := i + i; j < m; j += i {
				flags[j] = true
			}
		}
	}
	fmt.Printf("Primes up to %8d %8d\n", m, count)
}

func main() {
	n := 4
	if len(os.Args) > 1 {
		if v, err := strconv.Atoi(os.Args[1]); err == nil {
			n = v
		}
	}
	for i := 0; i < 3; i++ {
		nsieve(10000 << (n - i))
	}
}
