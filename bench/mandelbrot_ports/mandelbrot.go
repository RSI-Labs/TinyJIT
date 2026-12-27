package main

import (
	"crypto/md5"
	"fmt"
	"math"
	"os"
	"strconv"
)

func mandel(cr, ci float64) int {
	zr, zi, tr, ti := 0.0, 0.0, 0.0, 0.0
	for iter := 0; iter < 50; iter++ {
		prod := math.Float64frombits(math.Float64bits((zr + zr) * zi))
		zi = prod + ci
		zr = tr - ti + cr
		tr = zr * zr
		ti = zi * zi
		if tr+ti > 4.0 {
			return 0
		}
	}
	return 1
}

func main() {
	n := 200
	if len(os.Args) > 1 {
		if v, err := strconv.Atoi(os.Args[1]); err == nil {
			n = v
		}
	}
	size := (n + 7) / 8 * 8
	chunk := size / 8
	inv := 2.0 / float64(size)
	xloc := make([]float64, size)
	for i := 0; i < size; i++ {
		prod := math.Float64frombits(math.Float64bits(float64(i) * inv))
		xloc[i] = prod - 1.5
	}
	pixels := make([]byte, size*chunk)
	for y := 0; y < size; y++ {
		prod := math.Float64frombits(math.Float64bits(float64(y) * inv))
		ci := prod - 1.0
		offset := y * chunk
		for x := 0; x < chunk; x++ {
			bytev := 0
			base := x * 8
			for k := 0; k < 8; k++ {
				bytev = bytev*2 + mandel(xloc[base+k], ci)
			}
			pixels[offset+x] = byte(bytev)
		}
	}
	fmt.Printf("P4\n%d %d\n", size, size)
	fmt.Printf("%x\n", md5.Sum(pixels))
}
