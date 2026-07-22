# gtest —— C++ 单元 / 集成测试框架

---
## 一、逻辑设计（面试怎么答）

### gtest 是什么？解决什么问题？

- gtest 是 Google 开源的 **C++ 测试框架**。核心：用**统一的宏**写测试用例，框架**自动发现、自动执行、自动汇总**成功/失败，并给出清晰报告。
- 没有它的痛点：手写 `if (结果 != 期望) cout << "错了"`，既零散又不能自动统计，改代码后无法快速回归验证。
- 有了 gtest：标准化断言 + 自动跑 + 结果统计。改完代码跑一遍，立刻知道有没有"改坏"（**回归测试**）。

### 面试话术：

▎ "gtest 是我们做测试的框架。它把测试用例标准化——用 `TEST` 宏写用例、用 `ASSERT/EXPECT` 系列断言校验结果，`RUN_ALL_TESTS` 自动跑完所有用例并汇总。好处是测试可复现、能自动回归：每次改完代码跑一遍测试，就能确认没有破坏已有功能。用例之间相互隔离，结果稳定。"

---
## 二、语法/技术点（只挑关键）

### ★ 1. 两种用例：TEST 与 TEST_F

```cpp
#include <gtest/gtest.h>

// 【普通用例】TEST(测试套件名, 用例名)
TEST(MathTest, Add) {
    EXPECT_EQ(add(1, 2), 3);   // 非致命断言：失败记录但继续往下执行
    ASSERT_EQ(add(2, 2), 4);   // 致命断言：失败立即终止【本用例】
}

// 【夹具用例】TEST_F(夹具类名, 用例名) —— 多个用例共享同一套初始化
class MyTest : public ::testing::Test {
protected:
    void SetUp()    override { /* 每个用例执行前跑 */ }
    void TearDown() override { /* 每个用例执行后跑 */ }
    MyDB db;   // 每个用例都会拿到一个全新的 db
};
TEST_F(MyTest, Case1) { db.insert(...); EXPECT_...; }
TEST_F(MyTest, Case2) { ... }   // 与 Case1 完全隔离，db 重新构造
```

**面试必分清的两组概念：**

| | TEST | TEST_F |
|---|---|---|
| 用途 | 独立用例，无共享 | 多个用例共享初始化/清理逻辑 |
| 初始化 | 用例里自己写 | 抽到夹具类的 `SetUp/TearDown` |

| | ASSERT_* | EXPECT_* |
|---|---|---|
| 失败后 | **致命**：立即终止当前用例 | **非致命**：记录失败但继续执行 |
| 用在 | 后续步骤依赖此条件（不满足没法继续） | 想一次性看到多个校验结果 |

### ★ 2. 断言家族

```cpp
EXPECT_EQ(a, b);  EXPECT_NE(a, b);        // 相等 / 不等
EXPECT_TRUE(x);   EXPECT_FALSE(x);        // 真 / 假
EXPECT_LT/LE/GT/GE(a, b);                 // < <= > >=
EXPECT_STREQ(s1, s2);                     // C字符串相等
// 把 EXPECT 换成 ASSERT 就是"致命版"
```

### ★ 3. main 与执行

```cpp
int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, &argv);   // 初始化框架、解析 gtest 参数
    return RUN_ALL_TESTS();                     // 跑所有 TEST/TEST_F 并汇总
}
```

### ★ 4.（了解）三级事件 & 测试隔离

- 三级事件（作用域从大到小）：
  - **Environment**（全局）：所有用例前/后各一次 —— 继承 `::testing::Environment`。
  - **TestSuite**（套件级）：`SetUpTestCase/TearDownTestCase`（static），整个套件前后各一次。
  - **TestCase**（用例级）：`SetUp/TearDown`，每个用例前后各一次。
- **测试隔离**：每个用例的夹具对象都会**重新构造**，用例间不共享状态 → 避免顺序依赖，结果可复现。

---
## 三、项目使用（重要：本项目用得很"轻"）

⚠️ 关键结论：**本项目 gtest 用得很轻，是拿它做"集成测试"，不是经典单元测试。**

- 只有 `server/user/test/`、`server/file/test/` 的 client 用了 `TEST(...)` 宏；`friend / message` 等只是**借用 `ASSERT_*` 断言**，没写标准用例。
- **完全没有用 `TEST_F` / 夹具 / 三级事件 / mock**。
- 典型形态 `server/user/test/user_client.cc`：

```cpp
TEST(用户子服务测试, 用户登录测试) {
    auto channel = _user_channels->choose();     // 从服务发现里选一个真实实例
    UserService_Stub stub(channel.get());
    brpc::Controller cntl;
    UserLoginReq req; req.set_nickname("猪妈妈"); req.set_password("...");
    UserLoginRsp rsp;
    stub.UserLogin(&cntl, &req, &rsp, nullptr);   // 发真实 RPC
    ASSERT_FALSE(cntl.Failed());                  // 校验没失败
    ASSERT_TRUE(rsp.success());                   // 校验业务成功
}

int main(int argc, char** argv) {
    // 先搭好 etcd Discovery + ServiceManager（连真实注册中心）
    // 再 InitGoogleTest + RUN_ALL_TESTS
}
```

- **本质**：先把 etcd 服务发现 + brpc 信道搭起来，然后每个 `TEST` 里向**真实跑着的 RPC 服务**发请求、校验响应 → 这是**集成测试**（测多个组件协作 + 真实网络链路），不是隔离的单元测试。

### 面试话术：

▎ "项目里 gtest 主要用于集成测试而非单元测试——测试客户端先通过 etcd 发现真实服务实例，再用 brpc stub 发起真实 RPC 调用，用 `ASSERT_*` 校验响应。它验证的是'服务发现 + RPC 链路 + 业务逻辑'整条链路是否打通，而不是隔离地测单个函数。所以项目里没用到夹具、mock 这些单元测试特性。"

---
## 四、面试可能问到的（延伸）

- **Q：ASSERT 和 EXPECT 区别？** → 致命 vs 非致命；ASSERT 失败立即终止用例，EXPECT 失败继续。后续依赖的条件用 ASSERT。
- **Q：TEST 和 TEST_F 区别？** → 独立用例 vs 共享夹具（`SetUp/TearDown`）。多个用例需要相同初始化就用 TEST_F。
- **Q：单元测试 vs 集成测试？** → 单元测试隔离测单个函数/类（依赖用 mock 替换）；集成测试测多个组件协作。**本项目是集成测试**（测真实 RPC 链路）。
- **Q：测试用例为什么要相互隔离？** → 避免用例间状态污染和顺序依赖，保证结果可复现。gtest 每个用例重建夹具对象来实现。
- **Q：什么是 mock？** → 用"假对象"替换真实依赖（如数据库/网络），让被测单元不依赖外部环境，可控可重复。gmock 提供 mock 能力。
- **Q：知道 TDD / FIRST 原则吗？** → TDD：先写测试再写实现。FIRST：Fast/Independent/Repeatable/Self-validating/Timely。

---
## 小结 / 自测

1. gtest 解决什么问题？→ 标准化测试 + 自动执行汇总 + 可回归。
2. ASSERT vs EXPECT？→ 致命(终止用例) vs 非致命(继续)。
3. TEST vs TEST_F？→ 独立用例 vs 共享夹具。
4. 三级事件？→ Environment(全局) / TestSuite(套件) / TestCase(用例)。
5. 本项目怎么用 gtest？→ 用得很轻，做集成测试（etcd 发现 + brpc 真实 RPC + 断言），无夹具无 mock。
6. 单元测试 vs 集成测试？→ 隔离测单个单元 vs 测多组件协作（本项目属后者）。
