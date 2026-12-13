# 轻阅读 Kindle 版 · 系统设计（备选方案 A：KOReader）

版本：v0.1（2026-12-13）
状态：备选方案。当前已选择「从零写原生阅读器」，见 [native-design.md](native-design.md)。

> 本文保留作为对照：如果以后服务端可以新增 OPDS/kosync、或希望用最小成本快速验证，可回到这条路线。

---

## 1. 可行性结论

### 1.1 能做什么

可以在 Kindle 电纸书上做一个「轻阅读」体验的阅读系统，包含：

- 账号登录、书架、书库、文件夹、搜索
- EPUB / PDF / TXT / MOBI / CBZ 阅读
- 中文排版、字体、字号、行距、页边距、主题
- 目录、书签、划线、笔记、阅读进度
- 与现有「轻阅读」服务端同步
- 电子墨水优化：局刷/全刷策略、无动画、灰度封面、低残影

### 1.2 不能做什么

| 想法 | 结论 | 原因 |
| --- | --- | --- |
| 把 `轻阅读V1.2.6.apk` 装到 Kindle 电纸书 | ❌ | Kindle 是 Linux + Java 框架，不是 Android，没有 ART/Dalvik |
| 真正替换 Kindle 固件 | ❌ 不建议 | 系统分区签名、驱动闭源；变砖风险高，且每代机型不同 |
| 在 Kindle 浏览器里跑现有 React 阅读器 | ❌ | 老 WebKit、无本地存储/离线、PDF.js 性能差、无墨水刷新控制 |
| 原厂系统彻底消失 | ⚠️ 部分 | 可以让 KOReader 成为日常主界面，但底层仍是 Kindle 固件 |

**准确定位**：不是「替换固件」，而是「用一个更适合中文阅读的壳层接管日常使用」——开机/唤醒后进入轻阅读，原厂界面只保留充电、Wi-Fi、亚马逊账号等底层设置。

---

## 2. APK 拆解要点

完整清单见 [apk-analysis.md](apk-analysis.md)，这里只列影响架构的结论。

| 项目 | 结果 |
| --- | --- |
| 包名 | `com.lightreader.app` |
| 体积 | 7.7 MB，680 个 entry |
| 运行时 | Capacitor（Android WebView）+ React 前端 |
| 前端资源 | `assets/public/assets/*.js`，含 Reader、Bookshelf、PDF.js worker |
| 服务端 | 自建 HTTP API，Bearer Token，书籍由服务端解析为目录/章节 |
| 阅读方式 | 章节文本 HTML + 章节图片；PDF 走 `/api/books/:id/pdf_stream`（支持 Range） |
| 特色功能 | 书架/书库/文件夹、书签、笔记、划线、TTS（本地/Edge）、AI 对话/释义、统计/成就、管理后台 |
| 阅读默认值 | 字号 20、行高 1.8、左右边距 20、上下边距 40；14 套主题，含「墨水屏」主题 |

**关键判断**：现有 App 是「瘦客户端 + 重服务端」架构，真正高质量的排版在服务端章节 HTML 和 WebView 里完成。Kindle 端不应复刻这条链路，而应改为**下载原文件 + 本地阅读引擎排版**，否则每一页都要联网，且无法离线。

---

## 3. Kindle 平台约束

以主流机型（Paperwhite 5 / Kindle 11 / Scribe）为基准：

| 维度 | 约束 | 设计影响 |
| --- | --- | --- |
| OS | Linux，无 Android 运行时 | 不能用 APK/HAP；只能跑 ARM Linux 程序 |
| CPU | 1 GHz 级双核/四核 | 禁动画、禁实时阴影/模糊；PDF 大页面要预渲染 |
| RAM | 512 MB 左右 | 不能同时缓存大量封面/页面；图片要缩略 |
| 屏幕 | 6"–10.2"，300 PPI，16 级灰度（Colorsoft 除外） | 只用黑白灰；封面需灰度化 + 抖动 |
| 刷新 | 局刷快但有残影，全刷闪黑 | 翻页局刷、章节/菜单全刷，可配置「每 N 页全刷」 |
| 输入 | 触摸，无实体键盘（部分机型无麦克风/扬声器） | 尽量少输入；登录用一次，之后 Token 长期有效 |
| 网络 | Wi-Fi，可能遇到强制门户/自签证书 | 下载要可断点续传；同步要离线排队 |
| 存储 | 用户分区 `/mnt/us`，几 GB 可用 | 书籍缓存目录可控，支持清理 |
| 浏览器 | 老 WebKit，仅作应急 | 不把浏览器作为产品路径 |

---

## 4. 方案对比

### A. KOReader + 轻阅读插件 / OPDS（推荐）

- 阅读内核：KOReader（Lua + C，专为电子墨水设计）
- 书籍来源：服务端 OPDS 目录，下载原文件到本地
- 进度同步：kosync 协议（KOReader 自带 Progress Sync 插件）
- 轻阅读特性：自定义 KOReader 插件（登录、书架、书库、笔记同步、AI 释义）
- 定制程度：中；可逐步加深，不影响阅读稳定性

**优点**：工作量最小、最稳、格式支持最好、社区持续维护。
**缺点**：UI 是 KOReader 风格，不是 1:1 复刻 APK；深度定制受 Lua/Widget 体系限制。

### B. Fork KOReader 做「轻阅读 OS」

- 在 A 的基础上改首页、菜单、主题、品牌，去掉不需要的功能
- 可做成开机直接进入的「轻阅读」界面
- **注意**：KOReader 是 GPLv3，分发修改版必须开源

**优点**：最接近「替代原厂系统」的观感。
**缺点**：维护成本高；每次上游升级要合并；插件生态可能不兼容。

### C. 从零写原生阅读器

- C/Lua + framebuffer（fbink）+ MuPDF + EPUB 引擎
- 需要自己实现排版、分页、字典、输入法、休眠、刷新、手势

**结论**：不建议。阅读器 80% 的难度在排版引擎和墨水刷新，KOReader 已经解决。

### D. Kindle Fire 安装 APK

- Kindle Fire 是 Android/Fire OS，可直接侧载 APK
- 现有 Capacitor 包大概率可运行；需要确认 Fire OS 版本、WebView 版本、是否依赖 GMS
- 但这是平板，不是电纸书，不能解决「墨水屏替代原厂系统」的需求

### E. 浏览器 PWA

- 依赖 Kindle 实验浏览器，无法离线、无法控制刷新、无法常驻
- 仅适合作为「临时看一章」的兜底

**推荐**：先做 A；验证后再决定是否投入 B。D 仅在设备是 Kindle Fire 时采用。

---

## 5. 推荐架构

```
┌────────────────────────────── Kindle ──────────────────────────────┐
│                                                                    │
│  轻阅读 Shell（可选，P3）                                          │
│  ┌────────────────┐   ┌────────────────┐   ┌───────────────────┐  │
│  │ 首页/书架/书库 │   │ 阅读器（KOReader）│  │ 设置/同步/下载    │  │
│  │ OPDS + 本地索引│   │ EPUB/PDF/排版   │   │ kosync + HTTP     │  │
│  └───────┬────────┘   └───────┬────────┘   └─────────┬─────────┘  │
│          │                    │                      │            │
│          └────────── /mnt/us/lightreader/ 本地缓存 ──┘            │
│                                                                    │
└──────────────────────────────────┬─────────────────────────────────┘
                                   │ Wi-Fi / HTTPS
┌──────────────────────────────────┴─────────────────────────────────┐
│                         轻阅读服务端（现有）                        │
│                                                                    │
│  /opds                  目录浏览、搜索、封面、下载链接              │
│  /api/kosync/*          阅读进度同步（kosync 兼容）                 │
│  /api/books/:id/file    原文件下载（EPUB/PDF/TXT…，支持 Range）     │
│  /api/books/:id/cover   封面缩略图（可选 ?w=300）                   │
│  /api/auth/*            现有登录/校验                               │
│  /api/notes|bookmarks   笔记/书签同步（P2）                         │
└────────────────────────────────────────────────────────────────────┘
```

### 5.1 为什么优先 OPDS + kosync，而不是先写插件

1. **零设备端代码**即可完成「浏览书库 → 下载 → 阅读 → 同步进度」闭环。
2. OPDS 是 KOReader 内置能力，稳定、可搜索、可分页。
3. kosync 是 KOReader 内置进度同步协议，服务端只需实现 4 个接口。
4. 插件只负责「轻阅读特有」的部分（书架分组、笔记、AI、品牌 UI），失败也不影响读书。

### 5.2 数据流

**首次使用**
1. 用户在 KOReader 设置 Wi-Fi。
2. 添加 OPDS 目录：`https://<server>/opds`，输入账号密码（Basic 或 Token）。
3. 浏览「书架 / 书库 / 文件夹」，点书下载。
4. 文件落到 `/mnt/us/lightreader/books/`，KOReader 打开。

**阅读中**
1. KOReader 本地排版、翻页，不依赖网络。
2. 每 2 页或 30 秒，把 `percentage + progress + document hash` 推到 kosync。
3. 打开书时先拉取服务端进度；若服务端更新时间更晚且位置不同，提示「跳转到其他设备的位置？」。

**离线**
- 下载队列持久化；恢复网络后继续。
- 进度先写本地队列，联网后批量重试，按时间戳去重。

---

## 6. 功能映射

优先级：P0 = 最小可用；P1 = 完整体验；P2 = 增强；Cut = 不做。

| 现有功能 | Kindle 实现 | 优先级 | 说明 |
| --- | --- | --- | --- |
| 登录 / 注册 | 插件登录，Token 持久化 | P0 | 设备上不提供注册，减少键盘输入 |
| 书架 | OPDS 根目录「书架」+ 可选插件首页 | P0 | 按最近阅读排序 |
| 书库 / 公共书库 | OPDS 分类 + 搜索 | P1 | 服务端生成目录 |
| 文件夹 / 合集 | OPDS 导航 | P1 | 与现有 `folders` 对应 |
| 书籍详情 | OPDS entry（简介/作者/格式/大小） | P1 | 封面 + 元数据 |
| 封面 | OPDS 封面链接，端侧灰度 + 缓存 | P1 | 建议服务端输出 300×400 |
| EPUB / TXT | KOReader 原生 | P0 | 主路径 |
| PDF | KOReader 原生 + 裁边/重排 | P0 | 大文件用 Range 下载 |
| MOBI / AZW3 | KOReader 支持 MOBI；AZW3 建议服务端转 EPUB | P1 | 转换在服务端做 |
| CBZ / 图片书 | KOReader 原生 | P2 | 漫画用户 |
| 目录 | KOReader 原生 | P0 | — |
| 翻页 / 手势 | KOReader 原生，自定义点按区域 | P0 | 左右点按、中间菜单 |
| 字号/行距/边距 | KOReader 排版菜单，预设对齐 App 默认值 | P0 | 20px/1.8/20/40 映射 |
| 主题 | KOReader 配色 + 自定义「墨水屏」主题 | P1 | 见 7.4 |
| 字体 | 内置思源宋体/霞鹜文楷，服务端字体可选 | P1 | 注意授权 |
| 书签 | KOReader 原生 + 服务端同步 | P2 | 位置格式需映射 |
| 划线 / 笔记 | KOReader 原生高亮 + 插件同步 | P2 | 需服务端字段兼容 |
| 阅读进度 | kosync 双向同步 | P0 | 核心 |
| 阅读统计 | KOReader statistics 插件 / 服务端统计 | P2 | 可选 |
| TTS | ❌ Cut（或仅蓝牙/扬声器机型） | Cut | 多数 Kindle 无扬声器，CPU 也不适合 |
| AI 对话 | ❌ Cut（可保留「AI 释义」入口） | P2 | 键盘输入 + 等待时间不适合墨水屏 |
| AI 释义 | 长按选中 → 插件请求 `/api/ai/explain` | P2 | 只读结果，避免聊天 |
| 成就 | 可选展示 | Cut | 与阅读主线无关 |
| 管理后台 | ❌ | Cut | 不在设备上做 |

### 6.1 明确砍掉的功能及理由

- **TTS**：Kindle 电纸书普遍无扬声器；本地 TTS 占 CPU、耗电；Edge TTS 需要持续联网。保留给手机/平板端。
- **AI 聊天**：墨水屏刷新慢、输入法难用、对话流式输出会造成大量残影。只保留「选中即释义」。
- **管理后台/成就**：低频、复杂表单，不适合 6 寸屏。
- **注册**：设备上只登录；注册引导到手机/网页。

---

## 7. UI / UX 设计

### 7.1 信息架构

底部三栏，和 APK 保持一致：

1. **书架**：继续阅读 + 最近阅读 + 分组
2. **书库**：公共书库 / 个人书库 / 文件夹 / 搜索
3. **我的**：账号、同步状态、存储管理、排版默认值、关于

### 7.2 首页示意（6 寸，2 列封面）

```
┌──────────────────────────────────┐
│ 轻阅读                  12:34 82%│
├──────────────────────────────────┤
│ 继续阅读                          │
│ ┌──────┐  书名                    │
│ │ 封面 │  作者 · 第 12 章 · 36%   │
│ │      │  ▓▓▓▓▓▓░░░░░░░░          │
│ └──────┘                          │
│                                  │
│ 最近阅读                          │
│ ┌──────┐ ┌──────┐ ┌──────┐       │
│ │      │ │      │ │      │       │
│ └──────┘ └──────┘ └──────┘       │
│  书名     书名     书名           │
│                                  │
├──────────────────────────────────┤
│   书架        书库        我的    │
└──────────────────────────────────┘
```

设计要点：

- 6 寸默认 **2 列封面**，Scribe 10 寸用 3–4 列；列表模式始终可用。
- 封面统一 3:4，圆角 0，1px 灰边；无阴影。
- 「继续阅读」卡片高度固定，避免首页跳动。
- 底部导航用文字 + 细线图标，选中态用反白/加粗，不用颜色。
- 空状态用一句话 + 一个按钮，不用插画（省流量、省渲染）。

### 7.3 阅读页

```
┌──────────────────────────────────┐
│ 书名                    第二章 12%│
│                                  │
│     正文第一段…………………………      │
│     …………………………………………          │
│                                  │
│     …………………………………………          │
│                                  │
│ 12/326                   20:15 78%│
└──────────────────────────────────┘
```

- 顶部：书名（左）、章节 + 百分比（右），1px 下划线。
- 底部：页码（左）、时间 + 电量（右）。
- 正文区域尽量大；状态栏可在菜单里关闭。
- 页边距默认左右 20、上下 40（与 App 默认一致），6 寸下可视情况缩到 16/32。
- 段首缩进 2 字符；中文两端对齐；英文断词关闭；标点悬挂开启。
- 图片：最大宽度 100%，灰度化，抖动；大图允许跨页。

### 7.4 手势

| 手势 | 行为 |
| --- | --- |
| 左侧 25% 点按 | 上一页 |
| 右侧 25% 点按 | 下一页 |
| 中间 50% 点按 | 显示/隐藏菜单 |
| 顶部下滑 | 目录 |
| 底部上滑 | 排版/主题 |
| 长按选中文字 | 字典 / 划线 / 笔记 / AI 释义 |
| 双指捏合 | 字号缩放（PDF 为页面缩放） |
| 从右边缘左滑 | 返回上一级 |

手势要可在设置中关闭/重映射，避免和 KOReader 默认冲突。

### 7.5 菜单

底部抽屉，一屏放下，最多两行：

```
┌──────────────────────────────────┐
│  目录      进度      排版      主题 │
│  书签      笔记      同步      设置 │
└──────────────────────────────────┘
```

- 打开菜单时全刷一次，关闭后局刷恢复正文。
- 菜单项用 48px 高点击区，适合手指。
- 危险操作（删除本地、清空缓存）二次确认。

### 7.6 电子墨水规则

| 场景 | 刷新策略 |
| --- | --- |
| 翻页 | 局刷（FAST） |
| 连续翻页每 N 页 | 全刷一次（默认 6，可调 0–20） |
| 打开书/章节跳转 | 全刷 |
| 打开/关闭菜单 | 全刷 |
| 输入框/键盘 | 局刷，关闭后全刷 |
| 图片/封面 | 灰度 + 抖动，避免大面积黑 |
| 加载中 | 静态文字 + 进度条，禁止旋转动画 |
| 夜间模式 | 深灰底 + 浅灰字，避免纯黑反色造成残影 |

### 7.7 视觉规范

- 颜色：只使用 `#000`、`#333`、`#666`、`#999`、`#CCC`、`#F4F4F4`、`#FFF`。
- 边框：1px `#CCC`；分割线 1px `#DDD`。
- 字号：正文 20–32；标题 24–36；辅助 14–16。
- 行高：1.5–2.0；默认 1.8。
- 圆角：0（墨水屏上圆角边缘容易脏）。
- 图标：线性、2px 描边、24×24，避免实心大块。

主题（沿用 App 的命名，做灰度适配）：

| 主题 | 背景 | 文字 | 备注 |
| --- | --- | --- | --- |
| 墨白 | `#F4F4F4` | `#000000` | 默认 |
| 米黄 | `#FBF6EC` | `#433A2E` | 暖光 |
| 羊皮纸 | `#F2EBD9` | `#53412B` | 护眼 |
| 护眼绿 | `#DCECD9` | `#243828` | 灰度屏上偏灰 |
| 夜间 | `#121212` | `#AAAAAA` | 残影最小 |
| 纯黑 | `#000000` | `#666666` | 仅 OLED/彩屏慎用 |

> 墨水屏没有背光色温联动，主题只影响对比度；不要做「跟随环境光」这类手机特性。

---

## 8. 技术设计

### 8.1 Kindle 端

#### 8.1.1 组成

```
koreader/
  plugins/
    lightreader.koplugin/
      _meta.lua
      main.lua            -- 插件入口、菜单注册、事件钩子
      api.lua             -- HTTP 客户端（登录、书架、下载、同步）
      config.lua          -- 服务器地址、Token、设备 ID、偏好
      sync.lua            -- kosync 进度推送/拉取、离线队列
      download.lua        -- 下载队列、断点续传、校验
      ui/
        home.lua          -- 可选：轻阅读首页
        library.lua       -- 书库浏览
        settings.lua      -- 账号/同步/存储
        widgets.lua       -- 封面格、进度条、空状态
      i18n/
        zh_CN.lua
```

#### 8.1.2 插件入口（示意）

```lua
-- main.lua
local WidgetContainer = require("ui/widget/container/widgetcontainer")
local UIManager = require("ui/uimanager")
local InfoMessage = require("ui/widget/infomessage")
local _ = require("gettext")

local LightReader = WidgetContainer:extend{
    name = "lightreader",
    is_doc_only = false,
}

function LightReader:init()
    self.ui.menu:registerToMainMenu(self)
    self.sync = require("sync"):new{ plugin = self }
end

function LightReader:addToMainMenu(menu_items)
    menu_items.lightreader = {
        text = _("轻阅读"),
        sorting_hint = "tools",
        sub_item_table = {
            { text = _("账号与服务器"), callback = function() self:showSettings() end },
            { text = _("同步阅读进度"), callback = function() self.sync:syncNow() end },
            { text = _("下载管理"), callback = function() self:showDownloads() end },
        },
    }
end

-- 打开书后拉取服务端进度
function LightReader:onReaderReady()
    self.sync:onReaderReady()
end

-- 翻页后节流推送
function LightReader:onPageUpdate(pageno)
    self.sync:onPageUpdate(pageno)
end

function LightReader:onCloseDocument()
    self.sync:flush()
end

return LightReader
```

#### 8.1.3 进度同步

KOReader 的 Progress Sync（kosync）已经实现了「文档指纹 + 位置 + 百分比 + 时间戳」，直接复用最稳。

- 文档 ID：KOReader 用文件内容的部分 MD5（`partial_md5`），服务端只存哈希，不存书名。
- 位置：EPUB 用 XPath/CFI 字符串，PDF 用页码。
- 推送：`PUT /syncs/progress`，Header `x-auth-user` / `x-auth-key`（密码 MD5）。
- 拉取：`GET /syncs/progress/{document}`。
- 冲突：比较 `timestamp`；服务端更新时间更晚才提示跳转。
- 节流：每 2 页或 30 秒；退出/休眠时强制 flush。

**与现有 `/api/books/:id/progress` 的映射**：

| kosync 字段 | 轻阅读字段 | 说明 |
| --- | --- | --- |
| `document` | `book.file_hash` | 服务端需为每本书生成稳定 hash |
| `progress` | `position` / `chapter_index` | 保留原始位置字符串 |
| `percentage` | `progress_percent / 100` | 0–1 与 0–100 换算 |
| `device` | `device_name` | 例如 `Kindle PW5` |
| `timestamp` | `last_read` | Unix 秒 |
| `device_id` | 设备 UUID | 首次生成后持久化 |

建议新增 `/api/kosync/*` 作为适配层，内部读写现有 `progress` 表，避免改手机端逻辑。

#### 8.1.4 下载

- 协议：HTTP/HTTPS，支持 `Range` 断点续传。
- 目标目录：`/mnt/us/lightreader/books/<book_id>_<slug>.<ext>`。
- 临时文件：`.part`，完成后原子重命名。
- 校验：`Content-Length` + 可选 SHA-256。
- 队列：同时 1 个任务（省内存），失败重试 3 次，指数退避。
- 存储管理：显示占用、按书删除、一键清理已读完缓存。
- 文件名：保留中文，去掉 `/ \ : * ? " < > |`。

#### 8.1.5 登录与安全

- 服务器地址支持 `http://` 与 `https://`；自签证书提供「信任此证书」开关（KOReader 有 `NetworkMgr`/`ssl` 配置）。
- Token 存 KOReader settings（明文风险可接受；不存密码）。
- 设备 Token 建议长期有效（例如 180 天），避免反复登录。
- 所有请求带 `User-Agent: LightReader-Kindle/<version>`，方便服务端区分设备。

#### 8.1.6 离线与异常

- 无网络：正常读本地书；同步队列落盘，联网后重试。
- 服务端 401：提示重新登录，不清空本地书。
- 下载失败：保留 `.part`，下次续传；显示「重试/删除」。
- 磁盘不足：下载前检查剩余空间（书大小 × 1.2）。
- 休眠：`onSuspend` 前 flush 进度；`onResume` 不自动联网，避免掉电。

### 8.2 服务端改造

现有 API 已覆盖登录、书架、书库、详情、进度、笔记、书签。需要新增/调整 4 类接口。

#### 8.2.1 OPDS 目录

建议路径：`/opds`（Atom XML，OPDS 1.2）

```
GET /opds
  ├── /opds/shelf            书架（in_bookshelf=1）
  ├── /opds/latest           最近阅读
  ├── /opds/libraries        公共书库列表
  ├── /opds/folders          个人文件夹
  ├── /opds/search?q=        搜索
  └── /opds/books/{id}       详情 + acquisition
```

条目示例：

```xml
<entry>
  <title>书名</title>
  <author><name>作者</name></author>
  <id>urn:lightreader:book:123</id>
  <updated>2026-12-13T10:00:00Z</updated>
  <summary>简介…</summary>
  <link rel="http://opds-spec.org/image" href="/api/books/123/cover?w=300"/>
  <link rel="http://opds-spec.org/image/thumbnail" href="/api/books/123/cover?w=150"/>
  <link rel="http://opds-spec.org/acquisition/open-access"
        type="application/epub+zip"
        href="/api/books/123/file"/>
</entry>
```

要点：

- 认证支持 HTTP Basic（KOReader OPDS 原生）或 `?token=`；建议 Basic + 设备 Token。
- 分页用 `start`/`next` 链接，每页 20–50 条。
- `type` 要准确：`application/epub+zip`、`application/pdf`、`text/plain`。
- 封面返回 300×400 灰度 JPEG/PNG（或端侧转换），减少流量。

#### 8.2.2 原文件下载

```
GET /api/books/{id}/file
  Authorization: Bearer <token>
  Range: bytes=0-1048575
→ 200/206, Content-Type, Content-Length, Content-Range
```

- PDF 已有 `/api/books/{id}/pdf_stream`，可复用并补 `Content-Disposition`。
- EPUB/TXT/MOBI 需要读取服务端原始文件；若现有库只存解析后的章节，需要保留/回填原文件。
- 不支持 Range 时，KOReader 也能整本下载，但大 PDF 体验差。

#### 8.2.3 kosync 兼容层

```
GET  /api/kosync/healthcheck                 → {"state":"OK"}
GET  /api/kosync/users/auth                  → {"authorized":"OK"}（401 失败）
PUT  /api/kosync/syncs/progress              → {"document":..., "timestamp":...}
GET  /api/kosync/syncs/progress/{document}   → {device, device_id, percentage, progress, timestamp}
```

- `x-auth-key` 是 MD5 密码；可与现有账号体系对接（服务端存 MD5 或代理校验）。
- `document` 用书文件 hash；若无法稳定生成，可用 `book_id` 的 SHA-1，但同一本书不同格式要区分。
- 返回 `percentage` 用 0–1 浮点，保留足够精度。

#### 8.2.4 笔记/书签（P2）

现有 `/api/notes`、`/api/bookmarks` 字段与 KOReader 高亮模型不同，需要适配：

| KOReader | 轻阅读 | 处理 |
| --- | --- | --- |
| `chapter` / `page` | `chapter_index` | 直接映射 |
| `text` | `text_content` | 原文 |
| `note` | `note_content` | 用户笔记 |
| `datetime` | `created_at` | 时间戳 |
| `color` / `drawer` | 无 | 丢弃或映射为「划线」 |

建议 P2 再做；MVP 只同步进度。

### 8.3 可选：轻阅读 Shell / Fork

目标：开机/退出书后回到「轻阅读」首页，而不是 KOReader 文件管理器。

两种做法：

1. **插件首页（轻量）**：在 KOReader 文件管理器上加一个「轻阅读」入口，点进去是自定义书架。改动小，但用户仍会看到文件浏览器。
2. **Fork 首页（彻底）**：把 KOReader 的 `filemanager` 首页替换成轻阅读首页；保留阅读器、设置、字典等模块。工作量大，需跟上游合并。

如果追求「替代原厂系统」的观感，可以再加：

- KUAL/KPM 启动项，把 KOReader 设为首选入口。
- 可选 upstart 自启（风险高，需按机型验证；不建议默认开启）。
- 隐藏原厂首页：仅保留长按电源键等入口回原系统。

> GPLv3：分发 Fork 或修改版 KOReader 时必须提供源代码。插件本身也建议 GPLv3 兼容。

---

## 9. 安装与部署

### 9.1 前置条件

- Kindle 机型在可越狱列表内（截至 2026-12：Véra 覆盖 PW5/KT5/KT6/PW6/Colorsoft/Scribe 1/2，固件约 5.17.1–5.19.6；更老机型用 WinterBreak/SpiderCat 等）。
- **5.20.x 及 2026 款新机目前没有公开越狱**，只能等或改用手机/平板。
- 越狱后立即关闭 OTA（飞行模式 + 屏蔽更新），否则固件升级会让越狱失效。

### 9.2 步骤

1. 记录机型与固件（设置 → 设备选项 → 设备信息）。
2. 按 [KindleModding 向导](https://kindlemodding.org/) 选择越狱方案并执行。
3. 安装 KPM（新方案通常自带）。
4. 搜索框执行：
   ```
   ;kpm update
   ;kpm install koreader
   ```
5. 首次启动 KOReader（约 15–30 秒），设置中文、字体、刷新。
6. 安装 `lightreader.koplugin` 到 `koreader/plugins/`。
7. 配置服务器地址、账号；添加 OPDS 目录；配置 Progress Sync 自定义服务器。
8. 下载一本 EPUB 和一本 PDF 做验收。
9. （可选）设置 KOReader 为默认启动项。

### 9.3 字体与字典

- 内置：思源宋体（Noto Serif SC）、霞鹜文楷（LXGW WenKai）、思源黑体。
- 放置：`koreader/fonts/`，KOReader 会自动扫描。
- 字典：`koreader/data/dict/`，推荐汉语词典 + 英汉词典；长按选词即可查。
- 注意字体授权：思源/霞鹜均可商用/再分发（保留许可证）。

---

## 10. 里程碑

### P0 · 可行性验证（0.5–1 天）

- 越狱、KPM、KOReader 安装成功
- 中文 EPUB/PDF 打开正常，字体/翻页/休眠可用
- OPDS 能连测试目录并下载
- kosync 能推/拉进度

**验收**：断网后能连续阅读 30 分钟；重开书回到上次位置。

### P1 · 服务端 OPDS + kosync（3–5 天）

- `/opds` 根/书架/书库/搜索/封面
- `/api/books/:id/file`（Range）
- `/api/kosync/*`
- 灰度封面缩略图
- KOReader 配置文档

**验收**：不写任何 Kindle 代码，完成「登录 → 浏览 → 下载 → 阅读 → 同步」闭环。

### P2 · 轻阅读插件 MVP（1–2 周）

- 账号/服务器设置、Token 持久化
- 书架/书库列表（可先用 KOReader Menu）
- 下载管理与断点续传
- 进度同步状态、手动同步
- 错误提示、离线队列

**验收**：在 Kindle 上完成登录和下载；换设备后进度能接上。

### P3 · 体验打磨（2–3 周）

- 自定义首页/封面格/继续阅读
- 排版预设、主题、状态栏
- 书签/笔记同步
- 存储管理、缓存清理
- 简体中文文案、图标

**验收**：日常使用不再需要进入 KOReader 文件管理器。

### P4 · 可选定制系统（1–2 月）

- Fork KOReader 首页/菜单/品牌
- 开机自启（按机型验证）
- OTA 屏蔽、恢复流程
- GPL 源码发布

**验收**：开机 10 秒内进入轻阅读；原厂界面仅用于底层设置。

---

## 11. 风险与对策

| 风险 | 影响 | 对策 |
| --- | --- | --- |
| 机型/固件不支持越狱 | 方案无法落地 | 先确认机型；5.20+/2026 款等新方案 |
| 固件自动更新导致越狱失效 | 设备变砖/回到原厂 | 越狱后立即关 OTA；文档写清楚 |
| KOReader 插件 API 变动 | 插件失效 | 锁定 KOReader 版本；只使用稳定接口；提供降级 |
| 服务端没有原文件 | 只能读章节 HTML，排版差 | 保留/回填原文件；或服务端按需生成 EPUB |
| PDF 性能差 | 大文件翻页慢 | 预渲染、裁边、限制单页像素；建议用户转 EPUB |
| 中文输入困难 | 登录/搜索体验差 | 设备端只登录；搜索用预设/拼音；Token 长期有效 |
| GPLv3 合规 | 无法闭源分发 Fork | 插件/Fork 开源；保留版权声明 |
| 自签证书/HTTP | 凭据泄露 | 优先 HTTPS；文档提示局域网风险 |
| 版权与内容 | 书库内容合规 | 仅同步用户自有/授权内容；不做内容分发 |

---

## 12. 待确认问题

1. **设备**：具体机型与固件版本？是否已越狱？还是 Kindle Fire？
2. **后端**：服务端代码是否可改？能否新增 OPDS、kosync、原文件下载？书库是否保留原文件？
3. **范围**：P0/P1 的「能看书 + 进度同步」是否足够？是否要复刻书架/书库/笔记/AI？
4. **形态**：接受 KOReader 风格（插件），还是必须做成独立「轻阅读」首页（Fork）？
5. **分发**：只自己用，还是要打包给其他用户（涉及 GPL、越狱风险提示）？

---

## 附录 A：现有 API → Kindle 用途

| 现有接口 | Kindle 用途 | 备注 |
| --- | --- | --- |
| `POST /api/auth/login` | 插件登录 | 返回 token |
| `GET /api/auth/verify` | 启动校验 | 401 重新登录 |
| `GET /api/books?in_bookshelf=1` | OPDS 书架 | 复用排序 |
| `GET /api/books?latest=1` | 最近阅读 | — |
| `GET /api/books/folders` | OPDS 文件夹 | — |
| `GET /api/books/personal` | 个人书库 | — |
| `GET /api/books/public/libraries` | 公共书库 | — |
| `GET /api/books/public` | 公共书库书籍 | — |
| `GET /api/books/{id}/detail` | OPDS entry | 元数据 |
| `GET /api/books/{id}/cover` | OPDS 封面 | 建议加 `?w=` |
| `GET /api/books/{id}/toc` | 不需要 | KOReader 解析原文件 |
| `GET /api/books/{id}/chapter` | 兜底 | 仅服务端有章节时 |
| `GET /api/books/{id}/pdf_stream` | PDF 下载 | 已支持 Range |
| **新增** `/api/books/{id}/file` | EPUB/TXT 下载 | 需原文件 |
| `GET/PUT /api/books/{id}/progress` | kosync 适配 | 字段换算 |
| `GET /api/books/{id}/bookmarks` | 书签同步（P2） | — |
| `GET /api/notes/{bookId}` | 笔记同步（P2） | — |
| `GET /api/preferences/reader/settings/mobile` | 默认排版 | 只读 |
| `GET /api/preferences/fonts` | 服务端字体 | P2 |
| `POST /api/ai/explain` | AI 释义 | P2，只读 |
| `/api/tts/*` | 不使用 | 无扬声器 |
| `/api/ai/chat` | 不使用 | 键盘/延迟不适合 |

## 附录 B：建议的 OPDS 分类

```
/opds
├── 继续阅读          （按 last_read 倒序，前 20）
├── 书架
│   ├── 全部
│   └── 文件夹…
├── 书库
│   ├── 个人
│   └── 公共书库…
├── 最近添加
└── 搜索
```

## 附录 C：验收清单

- [ ] 飞行模式连续阅读 30 分钟，翻页无卡顿
- [ ] 中文引号、省略号、破折号显示正常
- [ ] 字号 20/24/28 切换后分页正确
- [ ] 目录跳转后页码/百分比正确
- [ ] PDF 50 MB 可下载、可翻页、可裁边
- [ ] 断网 → 阅读 → 联网，进度自动补传
- [ ] 两台设备（手机 + Kindle）进度互相接续
- [ ] 删除本地书不影响服务端书架
- [ ] 休眠唤醒后回到原页
- [ ] 电量一晚掉电 < 3%
