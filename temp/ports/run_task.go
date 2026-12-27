package main

import (
	"fmt"
	"math/rand"
	"os"
)

func main() {
	const path = "temp/state.txt"
	for i := 0; i < 100; i++ {
		r := rand.Intn(1000000)
		s := fmt.Sprintf("%d\n", r)
		if err := os.WriteFile(path, []byte(s), 0644); err != nil {
			os.Exit(1)
		}
		back, err := os.ReadFile(path)
		if err != nil || string(back) != s {
			os.Exit(2)
		}
	}
	fmt.Println("ok 100")
}
