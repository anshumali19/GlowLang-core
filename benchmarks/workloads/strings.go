package main

import (
	"fmt"
	"strconv"
	"strings"
)

func main() {
	parts := []string{}
	for i := 0; i < 200000; i++ {
		parts = append(parts, "item"+strconv.Itoa(i))
	}
	total := 0
	for _, p := range parts {
		total += len(p)
	}
	csv := "a,b,c,d,e,f,g,h"
	n := 0
	for i := 0; i < 50000; i++ {
		n += len(strings.Split(csv, ","))
	}
	fmt.Println(total)
	fmt.Println(n)
}
