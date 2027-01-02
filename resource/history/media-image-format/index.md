# 图片附件格式: bmp 不再让整轮请求失败

## 基准

- 日期：2026-12-09
- 提交：`ca592326`
- 难度：B
- 分类：bug 修复

## 目标

会话 `sess-a8a6ec72b7a8-28548-fd9be45d-0000` 里 `agentxx_filesystem_read_media`
读了一张 `thumb2.bmp` (MIME `image/bmp`), 之后每轮 LLM 请求都失败:

```
[invalid_request_error] Input should be a valid string
```

要求:

1. 读到的 bmp 图片能正常投给模型 (当前整轮失败, 图也看不到);
2. 上游不认的图片格式不再让整轮请求失败 (宁可跳过这个附件并写清原因);
3. 同一会话历史里已经存下来的 `image/bmp` 附件也能自动恢复可用 (会话上下文
   里的 Base64 每轮重发, 不修就永远失败)。

## 范围

- `agent/lib`: 图片格式识别与 BMP→PNG 转换、附件发送前准备 (读取/规范化)、
  用户附件与工具结果附件两条投递路径、跳过原因说明
- 测试: 新增 `media_image_format` 模块 (格式识别 / BMP 解码 + PNG 编码 / 规范化)
- 文档: `docs/zh-cn/design/index.md` 多模态一节、`docs/zh-cn/design/implementation-notes.md`
  上游图片格式限制、`docs/en` 对应章节
- 不改对外 wire 协议、插件接口表、配置键

## 状态

已完成 (实现 + 测试 + 文档)。
