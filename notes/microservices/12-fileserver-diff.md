# FileServer:我的实现 vs 原版

> **对比对象**:我的 `myim/`(命名空间 `chat_im`)↔ 老师的 `server/`(命名空间 `bite_im`)
> **完成日期**:2026-07-26 &nbsp;|&nbsp; **测试**:9 单元 + 20 直连 + 12 集成,全绿
>
> 这篇只记**差异**。服务本身的设计逻辑(五角度)见 [`../12-fileserver.md`](../12-fileserver.md)。

---

## 零、一句话总结

功能与架构骨架一致(四个 RPC、三层类、Builder + DI、etcd 注册 + RR 发现),但我**修掉了原版 3 处真实缺陷**(含 1 个安全漏洞)、**补了 6 项健壮性增强**,并把测试从「有顺序依赖的 4 个 case」重写成「无共享状态的 12 个 case 矩阵」。

---

## 一、★ 我修掉的原版缺陷(面试最值得讲的部分)

### 1. 目录穿越漏洞(安全,最严重)

**原版**:下载接口直接把客户端传来的 `file_id` 拼进路径,**没有任何校验**。
```cpp
// server/file/source/file_server.hpp — GetSingleFile
std::string fid = request->file_id();
std::string filename = _storage_path + fid;   // ← fid 是不可信输入,直接拼路径
bool ret = readFile(filename, body);
```
客户端传 `file_id = "../../etc/passwd"` → 拼出 `./data/../../etc/passwd` → **读走宿主机任意文件**。`GetMultiFile` 同样问题。

> ⚠️ 注意区分:上传路径是安全的(file_id 由服务端 `uuid()` 生成)。**漏洞只在下载路径** —— 这正是「同一个字段,在一条路径上可信、在另一条路径上不可信」的典型陷阱。

**我的做法**:白名单校验,不通过直接拒绝。
```cpp
// myim/common/utils.hpp
inline bool validFileId(const std::string &fid) {
    if (fid.size() != kIdLen) return false;              // 固定 22 长度
    for (size_t i = 0; i < fid.size(); ++i) {
        if (i == kIdDash1 || i == kIdDash2) {            // 固定位置必须是 '-'
            if (fid[i] != '-') return false;
            continue;
        }
        const char c = fid[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;  // 其余只许小写 hex
    }
    return true;
}
```
在 `_loadOne()` 里**拼路径之前**调用。★ 关键是**白名单而非黑名单**:不是去过滤 `..`(黑名单容易被 `....//`、URL 编码等变形绕过),而是**只放行已知合法的字符集**,`/` `.` `\` 从根上进不来。

**验证**:`Negative.PathTraversalPayloadsAreRejected` 用 7 个载荷(`../../etc/passwd`、`..`、`.`、`/etc/passwd`、`a/b`、`....//....//etc/passwd`、`1234567/-12345678-1234`)逐个断言 —— RPC 仍然通(服务没崩)、`success=false`、且 `!rsp.has_file_data()`(没泄漏数据)。

### 2. 批量失败留下孤儿文件

**原版**:批量上传中任一个失败就整体 `return`,但**前面已经落盘的文件不会删**。
```cpp
// server/file/source/file_server.hpp — PutMultiFile
for (int i = 0; i < request->file_data_size(); i++) {
    std::string fid = uuid();
    bool ret = writeFile(_storage_path + fid, ...);
    if (ret == false) {
        response->set_success(false);
        return;      // ← 已写入的前 i 个文件永久留在磁盘上
    }
    ...
}
```
后果:客户端收到「整体失败」,**永远不知道那些 file_id**,这些文件成为无人引用、无人回收的**孤儿**,磁盘只增不减。

**我的做法**:记录本批已写路径,失败时回滚删除。
```cpp
// myim/file/source/file_service.hpp — PutMultiFile
std::vector<std::string> written;
for (int i = 0; i < request->file_data_size(); ++i) {
    if (_saveOne(request->file_data(i), &info, errmsg) == false) {
        size_t rollback = 0;
        for (const std::string &p : written) {
            std::error_code ec;
            if (std::filesystem::remove(p, ec)) ++rollback;
        }
        LOG_ERROR("... rolled back {}/{}", rollback, written.size());
        return;
    }
    written.push_back(_pathOf(info.file_id()));
}
```
这让批量接口在「全成功 / 全回滚」意义上**具备了原子性**。

**验证**:`Batch.PartialFailureRollsBackAlreadyWrittenFiles` —— 提交 `[正常文件, 超限文件]`,断言整体失败 + `file_info_size()==0`,并且**递归数磁盘上的文件数,前后必须相等**(而不是只看响应,那样测不出孤儿)。

### 3. 采信客户端声明的文件大小

**原版**:响应里的 `file_size` 直接回抄客户端说的数值。
```cpp
response->mutable_file_info()->set_file_size(request->file_data().file_size());
```
客户端声明 999999、实际只传 10 字节,服务端就会**如实转述这个谎**,而这个元信息会被上层存进消息里。

**我的做法**:以**实际落盘内容**为准。
```cpp
out->set_file_size(static_cast<int64_t>(content.size()));
```
**验证**:`PutGetSingle.ReportsActualSizeNotTheDeclaredOne` —— 内容 10 字节、声明 999999,断言返回 10。

> ▎面试话术:「凡是客户端能控制的字段都是不可信输入。`file_id` 我在下载路径上白名单校验,`file_size` 我不采信声明值而以落盘字节数为准 —— 服务端应该只相信自己观测到的事实。」

---

## 二、我补的健壮性增强(原版没做,不算 bug)

| # | 增强 | 原版 | 我的做法 | 为什么 |
|---|---|---|---|---|
| 1 | **两级 hash 分目录** | 全部平铺在 `data/` 一层 | `data/xx/yy/<file_id>`(取 id 前 4 位 hex) | 单目录几十万文件后,目录项查找、`readdir`/`ls`、备份都明显退化。每级 256 桶,把单目录文件数摊薄两个数量级(类似 git `objects/`) |
| 2 | **文件大小上限** | 无 | 10MB,超限明确拒绝 | 不限的话一个请求就能打满内存/磁盘;brpc 还有默认 64MB 消息体限制,与其在框架层不可预测地失败,不如业务层明确拒绝 |
| 3 | **空内容拒绝** | 不检查,会写出 0 字节文件 | 拒绝并返回原因 | 0 字节文件占着 id 和 inode,却没有任何价值 |
| 4 | **写失败检测更严** | `write()` 后查 `good()`,**然后**才 `close()` | `close()` **之后**再查 `good()` | 数据可能在 flush/close 阶段才失败(**磁盘满**是最典型的),先查后关会漏掉这类错误 |
| 5 | **存储目录递归创建 + 失败即退** | `umask(0); mkdir(path, 0775);` 单层、**不检查返回值** | `std::filesystem::create_directories` + 失败 `LOG_FATAL` + `abort()` | 分级目录需要递归创建;存储都建不起来的服务没有存在意义,应当快速失败而不是带病启动 |
| 6 | **RPC 超时** | `connect_timeout_ms = -1; timeout_ms = -1`(**完全不超时**) | 连接 1000ms / 请求 10000ms | ⚠️ 这条影响很大:不设超时时,一个卡死的服务端会让调用方**永久阻塞**,故障会顺着调用链扩散(级联失败)。超时是分布式系统的基本自保 |

另外几处小的:
- `uuid()`:原版**每次调用**都构造 `random_device` + `mt19937`(19937 位状态,开销不小);我用 `static thread_local` 只在每线程首次播种。随机部分也从 6 字节加到 8 字节(48→64 bit 熵)。
- 原版 `Discovery` 构造函数里,`ls` 失败只打日志、**没有 return**,接着就对失败的 response 调 `resp.keys().size()`;我把遍历放进 `else` 分支。
- 原版 `Discovery::~Discovery()` 只 `Cancel()`;我加了 `Wait()` 收干狼(虽然 etcd-cpp-apiv3 仍会打一句 `watcher does't exit normally`,那是库内部的无害消息)。
- 原版 `channel.hpp` 用了 `std::unordered_set` 但**没 include `<unordered_set>`**,靠其他头文件传递性引入才编过;我显式 include。
- 原版 `Registry::_lease_id` 声明为 `uint64_t`,而 `Lease()` 返回 `int64_t`(有符号性不一致);我用 `int64_t`。
- 原版 `Discovery` 成员**声明顺序与初始化列表顺序不一致**(声明 `_put_cb,_del_cb,_client,_watcher`,初始化写成 `_client,_put_cb,_del_cb`)—— 这里没有依赖关系所以无害,但 `-Wreorder` 会警告;我按使用顺序声明。
- 原版失败分支的 `errmsg` 有复制粘贴笔误:**写入**失败时写成「读取文件数据失败」。

---

## 三、测试的重写(差异最大的一块)

| | 原版 `server/file/test/file_client.cc` | 我的 `myim/file/test/` |
|---|---|---|
| 用例数 | 4(put single / get single / put multi / get multi) | **9 单元 + 20 直连 + 12 集成** |
| 分层 | 只有一层(集成) | **三层**:`unit_test`(无网络)→ `direct_client`(仅 brpc)→ `file_client`(etcd + 发现) |
| 状态共享 | ⚠️ 用**全局变量** `single_file_id` / `multi_file_id` 在 `TEST` 之间传 id | **无共享状态**,每个 case 自己上传自己读回 |
| 顺序依赖 | 有 —— 必须 put 先于 get 执行;`--gtest_filter` 单跑 get 就崩 | 无 —— 任何 case 可单跑、可乱序 |
| 内存 | 每个 case `new brpc::Controller()` / `new Rsp()` **从不 delete**(泄漏) | 全部栈对象 |
| 二进制保真 | 上传 `Makefile` / `.pb.h`(纯文本) | 载荷**含 `\0` 和 `0xFF`**,逐字节比对 |
| 负面用例 | 无 | 穿越 ×7、不存在的 id、空内容、超限 |
| 其他 | 无 | 回滚(数磁盘文件)、9MB 近上限、**8 线程 × 10 次并发**验 id 无碰撞、`request_id` 回填 |

★ 两个可讲的点:
1. **「测试之间不共享状态」** —— 用全局变量传数据会造成隐藏的顺序依赖,gtest 恰好按定义顺序执行才没暴露。正确做法是每个 case 自给自足。
2. **「把设计防御变成可执行断言」** —— `utils_uuid.never_contains_path_chars` 循环 2 万次断言生成的 id 永不含 `/`、`\`、`.`。安全属性不该只写在注释里,应该有测试守着。

---

## 四、有意保持一致的地方(以及为什么不改)

不是所有不同都是改进,这些我**刻意沿用原版**:

- **三层类结构** `ServiceImpl / Server / Builder` —— 这个骨架很好用,所有子服务共用一套,保留。
- **Builder 的调用顺序**`make_rpc_server` → `make_reg_object` —— 先能服务、再宣告存在(register-after-ready),原版顺序本来就是对的。
- **`SERVER_OWNS_SERVICE`** 把 service 生命周期交给 brpc。
- **etcd 租约 + KeepAlive 做健康检查**、`Registry`/`Discovery` 的职责划分、`ServiceManager` 的 `declared()` 白名单 + RR 轮转 —— 设计思路照搬。
- **不建数据库、file_id 即文件名、原始文件名不持久化** —— 这个边界划分是对的(见五角度笔记角度③)。
- **失败作为业务响应返回而非抛异常** —— 微服务健壮性的正确姿势。

---

## 五、工程约定上的替换(无优劣,只是我的选择)

| 项 | 原版 | 我的 |
|---|---|---|
| 命名空间 | `bite_im` | `chat_im` |
| proto | `import "base.proto"`,用了 proto3 `optional` | **自包含**,不用 `optional`(protoc 3.12 下 `optional` 是实验特性需额外 flag;message 字段本身就有 `has_xxx()`) |
| 生成物位置 | 与源码同目录 | `build/generated/`,不进源码树 |
| 注释/日志语言 | 中文 | **英文**(北美求职作品集) |
| logger 全局单例 | 头文件 + 全局对象 | C++17 `inline` 变量,无需额外 .cc |
| 文件操作 | POSIX `mkdir`/`umask` | `std::filesystem` |
| 业务实现的依赖 | `file_server.hpp` 一个文件里全包含 | 拆出 **`file_service.hpp` 不依赖 etcd**,使 Phase 3 能在无服务发现的情况下先跑通核心链路 |

★ 最后一条是有意的**可测试性设计**:业务逻辑不依赖服务发现,调试时能立刻分清「是文件读写错了」还是「服务发现没连上」。

---

## 六、面试怎么讲这些差异

▎「我参考了一份现成实现,但没有照抄 —— 我在复现过程中发现并修掉了三个问题。**最重要的是一个目录穿越漏洞**:下载接口把客户端传的 file_id 直接拼进文件路径,传 `../../etc/passwd` 就能读走宿主机任意文件。我的修法是白名单校验而不是过滤 `..`,因为黑名单容易被变形绕过,白名单从根上让危险字符进不来,而且我写了 7 个攻击载荷的测试守着它。

另外两个:**批量上传部分失败会留下孤儿文件**,我加了回滚让批量具备原子性,并用『数磁盘文件数』的方式测出来;**响应里的文件大小采信了客户端的声明值**,我改成以实际落盘字节数为准 —— 凡客户端能控制的都是不可信输入。

我还补了两级 hash 分目录、大小上限、RPC 超时(原版超时设成 -1 等于永不超时,一个卡死的下游会让调用方永久阻塞)。测试从 4 个有顺序依赖的用例重写成三层共 41 个断言的矩阵,包括并发和二进制保真。」

---

## 七、自测

- [ ] 原版的目录穿越漏洞在**哪个接口**?为什么上传路径没有这个问题?
- [ ] 为什么用白名单校验而不是过滤 `..`?
- [ ] 「孤儿文件」是怎么产生的?为什么客户端永远回收不了它们?
- [ ] 为什么 `file_size` 不能采信客户端声明值?还有哪些字段属于同类问题?
- [ ] `writeFile` 里为什么必须 `close()` 之后再检查错误?什么场景会漏?
- [ ] `timeout_ms = -1` 会导致什么后果?为什么超时是分布式系统的基本自保?
- [ ] 为什么要做两级 hash 分目录?几个文件之后才有必要?
- [ ] 用全局变量在 `TEST` 之间传 file_id 有什么问题?
- [ ] 为什么把 `file_service.hpp` 做成不依赖 etcd?
