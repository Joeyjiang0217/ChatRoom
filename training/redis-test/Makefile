main : main.cc
	g++ -std=c++17 $^ -o $@ -lredis++ -lhiredis -lgflags -pthread

.PHONY: clean
clean:
	rm -f main