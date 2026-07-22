all: main client

main : main.cc
	g++ -std=c++17 $^ -o $@ -pthread

client : client.cc
	g++ -std=c++17 $^ -o $@ -pthread

clean:
	rm -f main client