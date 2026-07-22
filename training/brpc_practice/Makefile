# ============ 编译器和编译选项 ============
CXX      := g++
CXXFLAGS := -std=c++17 -Wall -g

# ============ 链接的库 ============
# brpc 依赖一大堆库,顺序大致按文档示例
LIBS := -lbrpc -lleveldb -lgflags -lssl -lcrypto -lprotobuf -lpthread \
        -lspdlog -lfmt

# ============ 默认目标:同时构建 server 和 client ============
all: brpc_server brpc_client

# ============ 编译 server ============
# 依赖:server 源码 + protobuf 生成的 .pb.cc
brpc_server: brpc_server.cc main.pb.cc
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LIBS)

# ============ 编译 client ============
brpc_client: brpc_client.cc main.pb.cc
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LIBS)

# ============ 模式规则:从 .proto 自动生成 .pb.cc 和 .pb.h ============
# 修改 main.proto 后,执行 make 会自动跑 protoc 重新生成
%.pb.cc %.pb.h: %.proto
	protoc --cpp_out=./ $

# ============ 清理生成的产物 ============
clean:
	rm -f brpc_server brpc_client main.pb.cc main.pb.h

.PHONY: all clean