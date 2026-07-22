#!/bin/bash
# 一键编译脚本：在 Linux 虚拟机上运行
set -e

echo "==> 1. 用 protoc 生成 mini.pb.h / mini.pb.cc"
protoc --cpp_out=. mini.proto

echo "==> 2. 编译服务端 file_server"
g++ -std=c++17 -o file_server mini_file_server.cc mini.pb.cc \
    -lbrpc -lprotobuf -lgflags -lleveldb -lssl -lcrypto -lpthread

echo "==> 3. 编译客户端 file_client"
g++ -std=c++17 -o file_client mini_file_client.cc mini.pb.cc \
    -lbrpc -lprotobuf -lgflags -lleveldb -lssl -lcrypto -lpthread

echo ""
echo "编译完成！"
echo "  终端A 启动服务端:  ./file_server"
echo "  终端B 跑客户端:    ./file_client"
echo "  验证存储:          ls data/"
echo "  验证内容一致:      diff mini.proto downloaded_output"
