CXX      := g++
CXXFLAGS := -std=c++17 -Wall -g
LIBS_COMMON := -lspdlog -lfmt -lpthread -lgflags
LIBS_ETCD   := -letcd-cpp-api -lcpprest

all: demo_server demo_client

demo_server: demo_server.cc
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LIBS_COMMON) $(LIBS_ETCD)

demo_client: demo_client.cc
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LIBS_COMMON) $(LIBS_ETCD) -lbrpc -lleveldb -lssl -lcrypto -lprotobuf

clean:
	rm -f demo_server demo_client

.PHONY: all clean