# 实现差异笔记

**每当我自己从零实现完一个微服务,就在这里写一个文件,记录「我的实现和原版不一样的地方」。**

和 `notes/` 根目录的分工:

| | `notes/NN-服务名.md`(根目录) | `notes/microservices/NN-服务名-diff.md`(本目录) |
|---|---|---|
| 写什么 | 这个服务**本身**怎么设计(五角度:职责边界 / 接口契约 / 数据模型 / 组装启动 / 请求调用链) | 我的 `myim/` 实现 **vs** 老师的 `server/` 原版,**差异**在哪 |
| 什么时候写 | 复习完(流程 A 结束) | 自己实现并测试通过后(流程 B 收尾) |
| 面试用途 | 讲「这个系统是怎么设计的」 | 讲「我做了什么、发现了什么、为什么这么改」 |

差异笔记的固定结构:

```
零、一句话总结
一、★ 我修掉的原版缺陷      ← 最有价值,面试主打
二、我补的健壮性增强
三、测试的重写
四、有意保持一致的地方(以及为什么不改)   ← 证明是判断而非无脑改
五、工程约定上的替换(无优劣)
六、面试怎么讲这些差异(▎话术)
七、自测
```

> 第四节很重要:如果只列「我改了什么」,像是在挑刺;把「哪些我认为原版是对的、所以保留」也写清楚,才显示这是**有判断的取舍**。

完整规范见仓库根目录的 [`WORKFLOW.md`](../../WORKFLOW.md) 第五节。

## 索引

> ⚠️ **编号按完成顺序,不按拓扑顺序。** 13–17 是早先给 User/Friend/Message/Transmite/Gateway 预留的号,
> 所以后来插进来的 SpeechServer 排到 **18**,不去挤占预留号。

| 编号 | 服务 | 五角度笔记 | 差异笔记 | 实现状态 |
|---|---|---|---|---|
| 12 | FileServer | [`../12-fileserver.md`](../12-fileserver.md) | [`12-fileserver-diff.md`](12-fileserver-diff.md) | ✅ `myim/` 已实现,41 项测试全绿 |
| 13 | UserServer | ✅ [`../13-user.md`](../13-user.md)(含 B1/B2 深挖) | ✅ [`13-user-diff.md`](13-user-diff.md) | ✅ `myim/user` 已实现,**82 项测试全绿** + 跨服务契约交接检查 |
| 14 | FriendServer | ✅ [`../14-friend.md`](../14-friend.md) | ✅ [`14-friend-diff.md`](14-friend-diff.md) | ✅ `myim/friend` 已实现,**69 项测试全绿**(24 单测 + 38 直连 + 7 端到端) |
| 15 | MessageServer | ✅ [`../15-message-mq.md`](../15-message-mq.md)(存储侧 + MQ) | ✅ [`15-message-diff.md`](15-message-diff.md) | ✅ `myim/` 已实现,**82 项测试全绿** + ASan 关停验证 |
| 16 | TransmitServer | ✅ [`../16-transmite.md`](../16-transmite.md)(独立成篇,含 A1 深挖) | ✅ [`16-transmit-diff.md`](16-transmit-diff.md) | ✅ `myim/transmit` 已实现,**37 项测试全绿**(项目第一个 MQ 生产者) |
| 17 | GatewayServer | ⬜ **待复习**(先实现、复习留后) | ✅ [`17-gateway-diff.md`](17-gateway-diff.md) | ✅ `myim/gateway` 已实现,**73 项测试全绿**(22 单测 + 38 集成 + 13 端到端) |
| **18** | **SpeechServer** | ✅ [`../18-speech.md`](../18-speech.md) | ✅ [`18-speech-diff.md`](18-speech-diff.md) | ✅ `myim/` 已实现,51 项测试全绿(零上游调用) |
| **19** | **后台服务部署** | — *(不是微服务,无五角度笔记)* | ✅ [`19-deploy-diff.md`](19-deploy-diff.md) | ✅ `myim/deploy/` 12 个容器全 healthy,**13 项端到端对着容器全绿** |
