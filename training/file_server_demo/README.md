# file_server_demo —— 精简版文件存储服务实验

这是从 `cpp-chatsystem` 的 FileServer 抽出来的最小可运行版本。
**砍掉了 etcd 服务注册和 spdlog 日志**，只保留核心：brpc RPC + 文件读写 + 唯一ID。
业务逻辑（上传生成ID写盘、下载凭ID读盘）和真实工程一模一样。

## 文件说明

| 文件 | 作用 |
|------|------|
| `mini.proto`           | 接口契约：定义请求/响应结构 + FileService 两个方法 |
| `mini_file_server.cc`  | 服务端：实现上传 PutSingleFile / 下载 GetSingleFile |
| `mini_file_client.cc`  | 测试客户端：上传一个文件拿到 file_id，再下载回来验证 |
| `build.sh`             | 一键编译脚本 |

## 依赖

需要在 Linux 上装好（你的虚拟机里应该已经有了，brpc_practice 能跑就说明有）：
- `protobuf` + `protoc`
- `brpc`（连带 gflags / leveldb / ssl / crypto）
- g++（支持 C++17）

## 怎么跑

```bash
# 0. 进入目录
cd ~/Desktop/ChatRoom/file_server_demo

# 1. 编译
chmod +x build.sh
./build.sh

# 2. 终端A：启动服务端（会一直阻塞运行）
./file_server
#   看到 "FileServer 已启动, 监听 10002, 存储目录 ./data/" 即成功

# 3. 终端B：跑客户端（默认上传 mini.proto）
./file_client
#   也可以指定上传别的文件： ./file_client some_file.txt

# 4. 验证
ls data/                         # 能看到一个 uuid 命名的文件 = 上传成功
diff mini.proto downloaded_output  # 无输出 = 上传下载内容完全一致，闭环成功！
```

## 你应该观察到什么

1. `data/` 目录里多出一个名字像 `a3f1-b27c0e-0001` 的文件 —— 这就是"文件存哪了"，
   注意它的文件名是 uuid（file_id），不是原始文件名。
2. 服务端终端打印 `[上传]...` 和 `[下载]...` 日志。
3. 客户端打印拿到的 `file_id`。
4. `diff` 没有任何输出 —— 证明二进制读写没丢一个字节。

## 和真实工程的差异

- 真实工程多了 **etcd 注册/发现**：服务端启动后向 etcd 登记自己，
  客户端不写死 IP，而是从 etcd 动态查到服务端地址。
- 真实工程用 **spdlog** 打日志（这里用 cout 代替）。
- 真实工程还有**多文件**上传下载（这里只做了单文件，逻辑就是套个循环）。
- **入库不在 FileServer**：file_id 由调用方（user/message 服务）存进数据库，
  FileServer 自己不碰数据库。
