package main

import (
	"fmt"
	"os"
	"strconv"
)

func main() {
	n := 512
	if len(os.Args) > 1 {
		if v, err := strconv.Atoi(os.Args[1]); err == nil {
			n = v
		}
	}
	size := n * n
	a := make([]int32, size)
	b := make([]int32, size)
	d := make([]int32, size)
	c := make([]int32, size)
	for i := 0; i < size; i++ {
		a[i] = int32((i*7 + 3) % 10)
		b[i] = int32((i*3 + 1) % 10)
	}
	var sumAdd int64
	for i := 0; i < size; i++ {
		v := a[i] + b[i]
		d[i] = v
		sumAdd = (sumAdd + int64(v)) % 1000003
	}
	var sumMul int64
	for r := 0; r < n; r++ {
		for col := 0; col < n; col++ {
			var s int32
			for k := 0; k < n; k++ {
				s += a[r*n+k] * b[k*n+col]
			}
			c[r*n+col] = s
			sumMul = (sumMul + int64(s)) % 1000003
		}
	}
	fmt.Println(sumAdd, sumMul)
}
