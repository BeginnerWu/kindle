# APK / 现有工程拆解与功能清单

分析对象：

- `F:\opencode\read\轻阅读V1.2.6.apk`（7.7 MB）
- `F:\opencode\read`（HarmonyOS 工程，`com.HiReader.app`，v1.0.0）

两者是同一产品的两个壳：Android 用 Capacitor，HarmonyOS 用 ArkTS；前端页面、PDF.js、接口协议高度一致。APK 内的 JS 已压缩，因此功能细节以 HarmonyOS 工程的可读源码为准。

---

## 1. APK 结构

```
轻阅读V1.2.6.apk
├── AndroidManifest.xml
├── classes.dex … classes9.dex
├── assets/
│   ├── capacitor.config.json
│   ├── capacitor.plugins.json
│   ├── native-bridge.js
│   └── public/
│       ├── assets/
│       │   ├── Reader-*.js              阅读器主逻辑
│       │   ├── ReaderDialogs-*.js
│       │   ├── ReaderSettingsPanel-*.js
│       │   ├── ReaderTocDrawer-*.js
│       │   ├── ReaderTtsPanel-*.js
│       │   ├── Bookshelf-*.js
│       │   ├── Profile-*.js
│       │   ├── Login-*.js
│       │   ├── ImageReader-*.js
│       │   ├── vendor-pdf-*.js
│       │   └── pdf.worker-*.mjs
│       ├── cmaps/                        PDF.js 中日韩 CMap
│       └── *.png
├── res/
├── resources.arsc
└── META-INF/
```

关键配置：

```json
{
  "appId": "com.lightreader.app",
  "appName": "轻阅读",
  "webDir": "dist",
  "server": { "androidScheme": "http", "cleartext": true, "allowNavigation": ["*"] },
  "plugins": { "CapacitorHttp": { "enabled": true } }
}
```

Capacitor 插件：`keep-awake`、`app`、`status-bar`。说明 Android 端主要是「WebView + 常亮 + 状态栏」，没有原生阅读引擎。

### 结论

- APK 本质是 **React 单页应用 + WebView 壳**。
- 阅读排版依赖浏览器 CSS/JS，PDF 依赖 PDF.js。
- 书库、章节解析在服务端完成。
- Kindle 电纸书没有 Android WebView，因此不能直接复用这个包。

---

## 2. HarmonyOS 工程结构

```
entry/src/main/ets/
├── common/           AppEvents, AppTheme, BookSort, ReadHistory, ReaderThemes
├── components/       AiChatTab, BookCell, BookCoverComp, LibraryTab,
│                     ProfileTab, ShelfTab, OptionPickerDialog, TextInputDialog
├── entryability/     EntryAbility
├── model/            ReaderModels（接口类型）
├── net/              LrApi（HTTP 客户端）
├── pages/            Index, Login, BookDetail, Reader, PdfReader, ImageReader,
│                     AdminCenter, AdminLibrary
├── service/          ReaderTts
├── store/            AppPrefs
└── resources/
    ├── rawfile/fonts/        lxgwwenkai.ttf, notoserifsc.otf
    └── rawfile/pdfjs/        shell.html, pdf.worker.mjs, cmaps, fonts
```

规模：27 个 ArkTS 文件，约 529 KB 源码；`ReaderPage.ets` 单文件约 139 KB，是主要复杂度所在。

技术栈：

- ArkUI 声明式 UI
- `@ohos.net.http` 访问服务端
- `Web` 组件承载章节 HTML / PDF.js
- `@kit.CoreSpeechKit`（本地 TTS）+ 服务端 Edge TTS
- 本地偏好：`AppPrefs`（服务器地址、Token、阅读设置）
- 深浅色：`AppTheme` + 媒体查询

---

## 3. 功能清单

### 3.1 页面

| 页面 | 作用 | 关键能力 |
| --- | --- | --- |
| Index | 主框架 | 底部三 Tab：书架 / 书库 / 我的 |
| Login | 登录/注册 | 服务器地址、用户名、密码；校验服务端 |
| ShelfTab | 书架 | 继续阅读、最近、分组、批量管理 |
| LibraryTab | 书库 | 个人/公共书库、文件夹、搜索、上传 |
| BookDetail | 详情 | 封面、作者、格式、简介、加入书架、开始阅读 |
| Reader | 文字阅读 | 目录、翻页、排版、主题、书签、笔记、划线、TTS、AI |
| PdfReader | PDF | PDF.js、Range 流式加载、页码进度 |
| ImageReader | 图片/漫画 | 章节图片、缩放、翻页 |
| ProfileTab | 我的 | 资料、统计、成就、设置、退出 |
| AdminCenter | 管理 | 用户、书库、AI、TTS、成就配置 |
| AdminLibrary | 书库管理 | 路径扫描、权限 |

### 3.2 阅读器能力

从 `ReaderPage.ets` 提取：

- 视图模式：`scroll`（滚动）、`h-page`（横向分页）、`instant`（无动画分页，默认）、`v-page`（纵向分页）
- 排版：字号、行高、左右/上下边距、字体、对齐（`justify` / `left`）、单双栏
- 主题：14 套（含「墨水屏」`e_ink`）
- 字体：系统 sans、思源宋体、霞鹜文楷、服务端上传字体
- 目录：TOC 抽屉，章节跳转
- 进度：章节 + 百分比 + 行号；服务端保存
- 书签：新增/删除/列表
- 笔记：划线高亮（黄/紫/下划线/波浪线）、笔记增删改
- 选中操作：复制、划线、笔记、AI 释义
- TTS：本地引擎 / Edge，语速、音色、定时关闭、自动翻章
- AI：整书问答、选中解释、元数据补全
- 图片：章节内图片、点击预览
- 手势：点按翻页、滑动、菜单

默认值：

| 设置 | 默认 |
| --- | --- |
| 字号 | 20 |
| 行高 | 1.8 |
| 左右边距 | 20 |
| 上下边距 | 40 |
| 字体 | sans |
| 对齐 | justify |
| 视图 | instant（无动画分页） |
| 分栏 | single |
| 主题 | light |

### 3.3 主题色板

| id | 名称 | 背景 | 文字 | 深色 |
| --- | --- | --- | --- | --- |
| light | 简约 | `#F9F9F9` | `#1F2937` | 否 |
| warm | 米黄 | `#FBF6EC` | `#433A2E` | 否 |
| apricot | 浅杏 | `#F7EAE0` | `#4A3428` | 否 |
| sepia | 羊皮纸 | `#F2EBD9` | `#53412B` | 否 |
| green | 护眼绿 | `#DCECD9` | `#243828` | 否 |
| mint | 青瓷 | `#E0EFEA` | `#1F3530` | 否 |
| blue | 晴空蓝 | `#E6F0FA` | `#1E293B` | 否 |
| pink | 樱粉 | `#F9EBEF` | `#3D242C` | 否 |
| gray | 素灰 | `#E5E9EC` | `#263238` | 否 |
| **e_ink** | **墨水屏** | `#F4F4F4` | `#000000` | 否 |
| dark | 夜间 | `#121212` | `#AAAAAA` | 是 |
| night | 纯黑 | `#000000` | `#666666` | 是 |
| slate | 深蓝夜 | `#1E293B` | `#CBD5E1` | 是 |
| coffee | 深咖 | `#2B2118` | `#A89F91` | 是 |

Kindle 端只保留前 6 套 + 夜间，并做灰度适配。

### 3.4 阅读器 HTML 渲染

`ReaderPage.buildHtml()` 把服务端章节内容包成 HTML，注入 CSS：

- CSS 变量：`--fs`（字号）、`--lh`（行高）、`--ta`（对齐）、`--ff`（字体）、`--fg`/`--bg`（主题）、`--pad-h`/`--pad-v`（边距）
- 段落：`p { margin: 0 0 0.9em; }`
- 图片：`img { max-width: 100%; height: auto; }`
- 高亮：`.lr-hl-y` 黄、`.lr-hl-p` 紫、`.lr-hl-u` 下划线、`.lr-hl-w` 波浪线
- TTS 当前句：`.lr-tts-cur`
- 分页逻辑：JS 计算页面高度，维护 `pg.cur` / `pg.total`，通过 `postMessage` 与 ArkTS 通信
- 进度上报：`page:cur:total:percent` 或 `scroll:y:percent`

这套 HTML/CSS 不能直接搬到 Kindle；KOReader 的 EPUB 排版引擎会接管。

---

## 4. 服务端 API 清单

从 `LrApi.ets` 提取（实际路径）：

### 认证

```
POST /api/auth/login
POST /api/auth/register
GET  /api/auth/verify
POST /api/auth/logout
GET  /api/public/settings
GET  /api/public/version
```

### 书籍 / 书架 / 书库

```
GET    /api/books?in_bookshelf=1&limit=1000
GET    /api/books?latest=1&limit=&offset=
GET    /api/books/{id}/detail
GET    /api/books/{id}/progress
PUT    /api/books/{id}/progress
PUT    /api/books/bookshelf/batch
DELETE /api/books/bookshelf/{id}
GET    /api/books/bookshelf/folders
POST   /api/books/bookshelf/folders
PUT    /api/books/bookshelf/folders/{id}/rename
DELETE /api/books/bookshelf/folders/{id}
PUT    /api/books/bookshelf/move
GET    /api/books/folders?sort=
POST   /api/books/folders
PUT    /api/books/folders/{id}/rename
DELETE /api/books/folders/{id}
GET    /api/books/personal?...
GET    /api/books/public/libraries?sort=
GET    /api/books/public?...
PUT    /api/books/move
POST   /api/books
DELETE /api/books/batch
DELETE /api/books/folders/batch
POST   /api/books/collection/detect
POST   /api/books/collection
GET    /api/books/{id}/collection-files
```

### 阅读内容

```
GET /api/books/{id}/toc?stream=true          SSE 风格目录
GET /api/books/{id}/chapter/{index}?href=    章节 HTML
GET /api/books/{id}/chapter/{index}?start=&end=
GET /api/books/{id}/pdf_stream                PDF（Range）
GET /api/books/{id}/image?path=               章节图片
GET /api/books/{id}/cover                     封面
GET /api/books/{id}/cover/default
```

### 书签 / 笔记

```
GET    /api/books/{id}/bookmarks
POST   /api/books/{id}/bookmarks
DELETE /api/bookmarks/{id}
GET    /api/notes/{bookId}
POST   /api/notes
PUT    /api/notes/{id}
DELETE /api/notes/{id}
```

### 偏好 / 字体 / TTS / AI / 统计 / 管理

```
GET  /api/preferences/reader/settings/mobile
PUT  /api/preferences/reader/settings/mobile
GET  /api/preferences/fonts
POST /api/preferences/fonts
DELETE /api/preferences/fonts/{name}

GET  /api/tts/status
POST /api/tts/generate
POST /api/tts/config
...

GET  /api/ai/status
GET  /api/ai/suggestions
GET  /api/ai/memories
POST /api/ai/chat
POST /api/ai/explain
POST /api/ai/metadata-complete?

GET  /api/stats/overview
GET  /api/stats/profile
GET  /api/stats/reading?period=
GET  /api/stats/reading-progress?limit=
GET  /api/achievements/my
POST /api/achievements/equip
POST /api/achievements/unequip

GET/POST/PUT/DELETE /api/admin/...
```

认证方式：`Authorization: Bearer <token>`；封面等图片接口支持 `?token=`。

### 对 Kindle 的意义

- 现有 API 已经覆盖「账号、书架、书库、详情、进度、笔记」，只缺 **OPDS** 和 **原文件下载**。
- `/api/books/{id}/pdf_stream` 已支持 Range，可直接复用。
- 章节接口是服务端解析结果，Kindle 端不应依赖它做排版；应优先下载原文件。

---

## 5. 可复用 / 需重做

| 模块 | 能否复用 | 说明 |
| --- | --- | --- |
| 账号/Token 协议 | ✅ | 插件直接调用 |
| 书架/书库数据模型 | ✅ | 映射到 OPDS |
| 书籍元数据/封面 | ✅ | 增加缩略图参数 |
| 阅读设置项 | ✅ 概念 | 值映射到 KOReader |
| 主题色板 | ✅ 部分 | 灰度化 |
| 章节 HTML/CSS 排版 | ❌ | KOReader 引擎替代 |
| PDF.js 阅读器 | ❌ | KOReader 内置 PDF 引擎 |
| TTS | ❌ | 硬件/功耗不适合 |
| AI 聊天 | ⚠️ 部分 | 只保留「释义」 |
| 管理后台 | ❌ | 不在设备端 |
| 统计/成就 | ⚠️ | 可选，P2 |

---

## 6. 关键代码位置（便于后续对照）

| 内容 | 文件 |
| --- | --- |
| API 客户端 | `entry/src/main/ets/net/LrApi.ets` |
| 数据模型 | `entry/src/main/ets/model/ReaderModels.ets` |
| 主框架 | `entry/src/main/ets/pages/Index.ets` |
| 阅读器 | `entry/src/main/ets/pages/ReaderPage.ets` |
| PDF | `entry/src/main/ets/pages/PdfReaderPage.ets` |
| 图片阅读 | `entry/src/main/ets/pages/ImageReaderPage.ets` |
| 书架 | `entry/src/main/ets/components/ShelfTab.ets` |
| 书库 | `entry/src/main/ets/components/LibraryTab.ets` |
| 我的 | `entry/src/main/ets/components/ProfileTab.ets` |
| 主题 | `entry/src/main/ets/common/ReaderThemes.ets` |
| 偏好 | `entry/src/main/ets/store/AppPrefs.ets` |
| TTS | `entry/src/main/ets/service/ReaderTts.ets` |
| 登录 | `entry/src/main/ets/pages/LoginPage.ets` |

---

## 7. 复现分析的命令

```powershell
# 列出 APK 内容
Add-Type -AssemblyName System.IO.Compression.FileSystem
$z=[System.IO.Compression.ZipFile]::OpenRead('F:\opencode\read\轻阅读V1.2.6.apk')
$z.Entries | Select-Object FullName,Length

# 解包
[System.IO.Compression.ZipFile]::ExtractToDirectory(
  'F:\opencode\read\轻阅读V1.2.6.apk',
  'F:\opencode\kindle\.ref_apk')

# 查接口路径
Select-String -Path 'F:\opencode\read\entry\src\main\ets\net\LrApi.ets' -Pattern '/api/'
```

> `.ref_apk/` 仅为分析用临时目录，不参与构建，可随时删除。
