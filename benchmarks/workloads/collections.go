package main

import (
	"fmt"
	"strconv"
)

func main() {
	l := []int64{}
	var i int64
	for i = 0; i < 1000000; i++ {
		l = append(l, i*2)
	}
	var s int64
	for _, x := range l {
		s += x
	}
	d := map[string]int64{}
	for i = 0; i < 200000; i++ {
		d["k"+strconv.FormatInt(i, 10)] = i
	}
	hits := 0
	for i = 0; i < 200000; i++ {
		if d["k"+strconv.FormatInt(i, 10)] == i {
			hits++
		}
	}
	fmt.Println(s)
	fmt.Println(hits)
}
