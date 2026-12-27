package main

import (
	"fmt"
	"os"
	"runtime"
)

func main() {
	osname := runtime.GOOS
	if osname == "darwin" {
		osname = "macos"
	}
	cwd, _ := os.Getwd()
	_ = os.Getpid()
	data, _ := os.ReadFile("/etc/hosts")
	n := len(data)
	fmt.Printf("%s\n%s\n%d %d %d %d\n", osname, cwd, n, data[0], data[n/2], data[n-1])
}
