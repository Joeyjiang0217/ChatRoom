# -I 告诉编译器去这个目录找 #include 的头文件
# 写法是相对路径：从 Makefile 所在目录（httplib_chat/）出发，向上一层就是 ChatRoom，再进 cpp-httplib
INCLUDES = -I../cpp-httplib

# 通用编译选项
CXXFLAGS = -std=c++17 -pthread $(INCLUDES)

all: chat_server chat_client

chat_server : chat_server.cc
	g++ $(CXXFLAGS) $^ -o $@

chat_client : chat_client.cc
	g++ $(CXXFLAGS) $^ -o $@

clean:
	rm -f chat_server chat_client