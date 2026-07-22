# etcd —— 分布式键值存储 / 服务注册与发现

---
## 一、逻辑设计（面试怎么答）

### etcd 是什么？解决什么问题？

- etcd 是一个**分布式、强一致的键值(KV)存储**，底层用 **Raft** 协议保证多节点数据一致。在微服务里，它扮演的角色是**服务注册与发现中心**。
- 解决的痛点：微服务实例是**动态**的——随时扩容、下线、换 IP。调用方**绝不能把对方地址写死**。
- 解决方案 = **服务注册与发现**：
  - **服务提供者**启动时，把 `服务名 → 自己的地址` 注册到 etcd。
  - **服务调用者**从 etcd 查地址，并**监听变化**（谁上线、谁下线实时感知）。

### etcd 的三个关键机制（面试骨架）

1. **租约(Lease) + 保活(KeepAlive)**：注册的 key 绑定一个几秒的租约，靠 KeepAlive 心跳不断续期。**服务一旦挂掉，心跳停止，租约到期，key 自动被删除** → 这就是天然的**健康检查 / 故障自动下线**。
2. **Watch 监听**：调用方订阅某个目录（如 `/service/user`），有实例上线(PUT)/下线(DELETE)时，etcd **实时推送**事件。
3. **CAP 中选 CP**：基于 Raft，**强一致**。宁可短暂不可用，也不返回不一致的错误数据。（对比 Eureka 是 AP）

### 面试话术：

▎ "微服务实例是动态变化的，地址不能写死，所以要有服务注册与发现。我们用 etcd：服务提供者启动时把自己的地址注册进去，并绑定一个租约、用 KeepAlive 心跳续期——一旦服务挂了心跳停，租约到期 key 自动删除，实现故障自动下线。调用方先全量拉取已有实例，再用 Watch 监听增量变化，实时感知上线下线。etcd 基于 Raft 是强一致的 CP 系统，保证大家看到的服务列表一致。"

---
## 二、语法/技术点（只挑关键）

### ★ 1. 注册端：建租约 → put 带租约的 key

```cpp
#include <etcd/Client.hpp>
etcd::Client client("http://127.0.0.1:2379");

auto keep = client.leasekeepalive(3).get();  // 建 3 秒租约 + 自动续期；.get() 异步转同步
uint64_t id = keep->Lease();                 // 取租约 id
client.put("/service/user/instance-1", "10.0.0.1:10003", id).get();  // 带租约注册
// 一旦进程退出 → keep 停止续期 → 3秒后租约到期 → key 自动消失
```

### ★ 2. 发现端：先全量拉，再 watch 增量

```cpp
auto resp = client.ls("/service/user").get();          // ① 全量拉取已有实例
for (int i = 0; i < resp.keys().size(); i++)
    put_cb(resp.key(i), resp.value(i).as_string());    //   逐个交给回调处理

etcd::Watcher w(client, "/service/user",               // ② 监听后续增量变化
    std::bind(&Discovery::callback, this, std::placeholders::_1), true);
```

### ★ 3. 三个必记的 C++ 语法点

- **`pplx::task` + `.get()` = 异步转同步**：etcd 的接口返回的是异步任务(task)，`.get()` **阻塞等待结果**，把异步调用写成同步风格。
- **`std::function + std::bind + std::placeholders::_1`**：把**成员函数**绑成回调传给 Watcher。`std::bind(&Discovery::callback, this, _1)` = "把 this 对象的 callback 成员函数打包成一个可调用对象，第一个参数占位待填"。
- **RAII 管理生命周期**：租约和监听的生命周期绑在对象上——**析构函数里调 `Cancel()`**（停 KeepAlive / 停 Watcher），对象销毁自动清理，不泄漏。

---
## 三、项目使用（你老师的真实封装）

`server/common/etcd.hpp`，封装成两个类：

### Registry —— 服务提供者用（注册 + 保活）

```cpp
class Registry {
public:
    Registry(const std::string &host)
        : _client(std::make_shared<etcd::Client>(host)),
          _keep_alive(_client->leasekeepalive(3).get()),   // 建 3 秒租约
          _lease_id(_keep_alive->Lease()) {}
    ~Registry() { _keep_alive->Cancel(); }                 // RAII：析构停续期
    bool registry(const std::string &key, const std::string &val) {
        auto resp = _client->put(key, val, _lease_id).get();   // put 带租约
        return resp.is_ok();
    }
private:
    std::shared_ptr<etcd::Client>    _client;
    std::shared_ptr<etcd::KeepAlive> _keep_alive;
    uint64_t _lease_id;
};
```

### Discovery —— 服务调用者用（全量拉 + watch）

```cpp
class Discovery {
public:
    using NotifyCallback = std::function<void(std::string, std::string)>;
    Discovery(host, basedir, put_cb, del_cb) : ... {
        auto resp = _client->ls(basedir).get();            // ① 全量拉
        for (每个 key) _put_cb(key, value);                //   逐个回调
        _watcher = make_shared<etcd::Watcher>(*_client, basedir,   // ② watch 增量
            std::bind(&Discovery::callback, this, std::placeholders::_1), true);
    }
    ~Discovery() { _watcher->Cancel(); }                   // RAII：析构停监听
private:
    void callback(const etcd::Response &resp) {
        for (auto &ev : resp.events()) {
            if (ev.event_type() == PUT)      _put_cb(ev.kv().key(), ev.kv().as_string());
            else if (ev.event_type() == DELETE_) _del_cb(ev.prev_kv().key(), ...);
        }
    }
    NotifyCallback _put_cb, _del_cb;
    std::shared_ptr<etcd::Watcher> _watcher;
};
```

### ★ 回调接到哪里去了？（etcd ↔ brpc 的交接点）

`_put_cb / _del_cb` 最终接到 `ServiceManager::onServiceOnline / onServiceOffline`（在 `channel.hpp`）：

- **实例上线** → `_put_cb` → `onServiceOnline` → 建一条 **brpc 信道**（`ServiceChannel::append`）。
- **实例下线** → `_del_cb` → `onServiceOffline` → 删掉那条 brpc 信道（`ServiceChannel::remove`）。

**这就是 etcd（发现）和 brpc（调用）之间的交接：etcd 感知到的变化，直接驱动 brpc 信道的增删。**

### ★ 两个必答的架构问题

1. **引导问题(bootstrap) —— 微服务怎么知道 etcd 在哪？**
   → etcd 的地址**写死在配置文件**里（`-registry_host=http://10.0.0.235:2379`）。这是唯一固定的"引导地址"：服务先靠它连上 etcd，再从 etcd 动态发现其它所有服务。（先有鸡还是先有蛋 → 引导地址就是那只"鸡"。）
2. **弹性扩容 —— 新加一个实例怎么加入集群？**
   → 新实例只要启动时把自己注册进 etcd，etcd 的 Watch 就会**自动推送**给所有关心它的调用方，调用方自动建信道、开始给它分流量。**现有服务零改动、零重启。**

### 面试话术：

▎ "我们把 etcd 封装成 Registry 和 Discovery 两个类。Registry 给服务提供方用：构造时建 3 秒租约、注册地址，靠 KeepAlive 续期，析构时 Cancel，用 RAII 管理生命周期。Discovery 给调用方用：构造时先 `ls` 全量拉取已有实例，再建 Watcher 监听增量，PUT/DELETE 事件分别触发上线/下线回调。这两个回调接到 ServiceManager，直接驱动 brpc 信道的建立和删除——这就是服务发现和 RPC 调用的衔接点。etcd 地址本身写死在配置里作为引导地址。"

---
## 四、面试可能问到的（延伸）

- **Q：完整的服务注册与发现流程？** → 提供方 put 带租约的地址 + KeepAlive 续期；调用方 ls 全量 + Watch 增量；提供方挂了租约到期 key 自动删，调用方收到 DELETE 事件摘除。
- **Q：租约 / KeepAlive 有什么用？** → 自动健康检查：心跳停则 key 自动消失，实现故障自动下线，不用额外探活。
- **Q：etcd 在 CAP 里是什么？** → CP（Raft 强一致）。对比 Eureka/Nacos(AP) 优先可用性。
- **Q：为什么自己搭 etcd 而不用云服务？** → 学习/可控/不绑定云厂商。生产环境可换 AWS Cloud Map、ECS Service Connect、Consul、Nacos、ZooKeeper 等。
- **Q：微服务怎么找到 etcd（鸡生蛋问题）？** → etcd 地址是引导地址，写死在配置文件里。
- **Q：Watch 和轮询(polling)比好在哪？** → Watch 是服务端主动推送、实时且省资源；轮询有延迟且浪费请求。
- **Q：为什么要"先全量拉再 watch"？** → Watch 只能收到"之后"的变化，启动前已存在的实例得靠 `ls` 全量补齐，两者结合才不漏。

---
## 小结 / 自测

1. etcd 解决什么问题？→ 微服务动态地址不能写死，用它做服务注册与发现。
2. 三个关键机制？→ 租约+保活(自动下线) / Watch(实时感知) / Raft(CP 强一致)。
3. 三个语法点？→ `task.get()` 异步转同步 / `bind` 绑成员函数回调 / RAII 管租约与 watch。
4. 项目两个类？→ Registry(注册方) / Discovery(发现方)。
5. etcd ↔ brpc 怎么衔接？→ 回调接 ServiceManager，上线建信道、下线删信道。
6. 微服务怎么找到 etcd？→ 引导地址写死在 conf。
7. 新实例怎么加入集群？→ 注册进 etcd，Watch 自动推送，现有服务零改动。
