# 轻阅读 · Kindle 版（KPW3）

在 Kindle Paperwhite 3 上从零写一个原生阅读器，替代原厂阅读界面，直连现有「轻阅读」服务端 API。

**已确定的路线**

| 项 | 决定 |
| --- | --- |
| 设备 | Kindle Paperwhite 3（KPW3，第 7 代，armel，固件 5.16.2.1.1） |
| 形态 | 自研原生程序（C），KUAL 启动；不使用 KOReader，不 fork |
| 服务端 | **不改**，只适配现有 HTTP API |
| 开发环境 | Windows；用 GitHub Actions 交叉编译（`koxtoolchain` / `kindlepw2`） |
| 首版范围 | 文字章节 + 进度同步；PDF 放后期 |
| 接管程度 | 先与原生系统共存，稳定后再考虑开机直达 |
| 网络 | 自写 socket HTTP 客户端，仅 `http://`（局域网）；TLS 未链接 |

## 三条关键结论

1. **APK 装不进 Kindle。** Kindle 是 ARM Linux，不是 Android；那个 APK 只是 Capacitor/WebView 壳。
2. **不需要写 EPUB 解析器。** 服务端已经把书拆成「目录 + 章节 HTML + 图片」，Kindle 端只需要一个 **HTML 子集排版引擎**。
3. **越狱是前提。** KPW3 只能跑亚马逊签名的程序；越狱 + KUAL 才能运行自编译二进制。

## 架构

```
Kindle (C11, armel, 无第三方库)
  main ──┬─ app      书架 / 书库（个人+公共）/ 书架管理 / 目录（主流程，共享 screen）
         ├─ reader   阅读界面（分页 / 翻页 / 刷新策略 / 章节切换 / 进度 / 菜单 / 设置 / 书签 / 划线与笔记）
         ├─ quickpanel 全局快速设置浮层（顶部点按：飞行模式 / Wi-Fi / 亮度 / 同步 / 设置 / 关于本机）
         ├─ login    全屏登录页（首次启动 / 切换账号，屏内键盘输入）
         ├─ power    休眠/唤醒：自动待机、Kindle 电源键手动休眠/唤醒、磁吸保护套休眠与唤醒（备份/恢复画布）
         ├─ pdf      内置轻量 PDF 解析与灰度渲染（经典/流式 xref、对象流、Flate/LZW 等过滤、文字/图片/矢量）
         ├─ pdfview  PDF 阅读界面（左右翻页、适合页面/适合宽度/上下拖动、自动裁边、跳页、进度同步）
         ├─ download PDF 下载队列（Range 断点续传、.part 文件、下载管理页）
         ├─ hw       背光、Wi-Fi 扫描/连接、电源/霍尔传感器/电源键发现、设备与存储查询（lipc / wpa_cli / sysfs）
         ├─ ime      屏内键盘 + 拼音候选（中/英、符号页）
         ├─ pinyin   拼音音节候选表（pinyin_data.c 由 tools/gen_pinyin.ps1 生成）
         ├─ theme    3 套 8bpp 主题纸色/墨色调色（简白/羊皮纸/夜间）
         ├─ text     断行与分页（中英混排、避头尾、图片独占页）
         ├─ font     stb_truetype 栅格化 + LRU 字形缓存（mmap 字体，不占内存）
         ├─ image    stb_image 解码（JPEG/PNG/GIF/BMP）→ 8bpp 灰度 + 面积平均缩放
         ├─ ui       8bpp 灰度画布（字形混合、两端对齐、省略号截断）
         ├─ fb       /dev/fb0 + MXCFB ioctl（翻页 GC16_FAST + PARTIAL，全刷 GC16 + FULL）
         ├─ touch    /dev/input/event1（cyttsp4_mt → 点击 / 滑动 / 长按）
         ├─ screen   framebuffer + 字体 + 触摸，只开一次
         ├─ net      自写 HTTP/1.1（IPv4/IPv6、Content-Length、chunked）
         ├─ json     严格 JSON 解析（含 \uXXXX / 代理对）
         ├─ api      登录 / 书架 / 书库 / 文件夹 / 目录 SSE / 章节 / 进度 / 书签 / 笔记
         ├─ cache    章节 / 目录 / 书架 / 进度 / 书签 / 笔记 / 图片落盘（离线阅读）
         └─ html     章节 HTML 子集 → 段落文本 + 图片标记
```

- 章节：`GET /api/books/{id}/chapter/{i}` 返回 HTML → 本地解析、断行、分页
- 图片：章节 `<img>` 走 `/api/books/{id}/image?path=`，封面用书籍的 `cover` 字段，原始字节缓存，离线可看
- 书签：`GET/POST /api/books/{id}/bookmarks`、`DELETE /api/bookmarks/{id}`，并在本地缓存最近列表
- 书库：个人 `GET /api/books/personal`、文件夹 `GET/POST/PUT/DELETE /api/books/folders*`、移动/批量删除；公共 `GET /api/books/public/libraries` 与 `GET /api/books/public`；书架批量加入/移动/移出
- 笔记：`GET /api/notes/{bookId}`、`POST /api/notes`、`PUT/DELETE /api/notes/{id}`，整本笔记缓存到 `cache/books/<id>/notes.json`
- 输入：屏内键盘 + 拼音候选（`src/ime.c`），用于登录页、书库搜索、新建/重命名文件夹、写笔记、Wi-Fi 密码、修改服务器地址
- PDF（v0.10.0）：`GET /api/books/{id}/pdf_stream` 支持 Range → `src/download.c` 断点续传下载到 `cache/books/<id>/book.pdf`（`.part` 保留断点）→ `src/pdf.c` 内置轻量 PDF 引擎直接渲染为 8bpp 灰度页（不链接 MuPDF 等第三方库）；`src/pdfview.c` 提供翻页、缩放/裁边/跳页与进度同步
- 进度：`GET/POST /api/books/{id}/progress`，字段与 App 完全一致
- 登录：v0.8.3 起首次启动显示全屏登录页（服务器地址 / 用户名 / 密码），成功后写回 `config.ini [server]`，之后自动登录；快速设置 → 设置 → 用户管理可「切换账号」；仍可用 USB 编辑 `config.ini`
- 快速设置：任意界面点顶部 48px 或从顶部下滑（阅读页整条页眉都可）打开亮色面板（v0.8.2，v0.8.3 修正）：飞行模式（唯一无线开关）、Wi-Fi 管理页（进入即打开，扫描失败在页内提示并可重试）、亮度滑条、同步、设置（服务器地址 / 用户管理 / 自动休眠 / 下载管理 / 关于本机）；浅色面板 + 白色卡片 + 深色边框区分边界；`src/hw.c` 通过 lipc / `wpa_cli` / sysfs 访问硬件，扫描会轮询等待结果，工具缺失时回退或报告原因
- 休眠与唤醒（v0.9.0）：`src/power.c` 统一管理。自动休眠默认 5 分钟无触摸（`config.ini [device] auto_sleep`，0 关闭；快速设置 → 设置 →「自动休眠」循环切换 关闭 / 1 / 5 / 10 / 30 分钟并写回配置）；**按一下 Kindle 电源键即手动休眠，再按一下唤醒**（`src/power.c` 从 evdev 发现带 `KEY_POWER` 的电源键设备并读取按下事件，面板不放休眠按钮）；保护套合上（霍尔传感器 `hall_detect` 相对启动时的开盖基线发生变化并去抖）自动休眠；休眠时先画休眠页再清 `preventScreenSaver` 并请求 `powerd` 挂起，唤醒（电源键 / 开盖 / 触摸）后恢复原画布并整屏刷新，同时丢弃唤醒那一拍电源键/触摸事件，计时与自动休眠重新开始
- PDF 与下载管理（v0.10.0）：`src/pdf.c` 从零解析 PDF（经典 xref 表、1.5 xref 流、对象流、损坏 xref 时对象扫描兜底；Flate 含 PNG/TIFF predictor、LZW、ASCIIHex、ASCII85、RunLength 过滤；页面树/继承页面框/`/Rotate`；矢量路径填充与描边；图片含 DCT/JPEG、原始/Flate 采样、内联图片、`/SMask`；文字支持内嵌 TrueType、Type0 CID TrueType、ToUnicode/WinAnsi/Differences 映射及阅读字体兜底；Form XObject 与 ExtGState 透明度），加密 PDF 明确提示不支持；`src/download.c` + `lr_http_download()` 对 `/api/books/{id}/pdf_stream` 做流式下载与 `Range` 断点续传（服务器忽略 Range 时自动从头重下），文件保存在 `cache/books/<id>/book.pdf`（断点 `book.pdf.part`，元数据 `pdf.json`）；打开书架里的 PDF 会自动下载并进入 `src/pdfview.c` 阅读（左右三分之一/左右滑翻页，中央打开菜单：适合页面 ↔ 适合宽度、裁边开关、跳页、关闭；适合宽度下上下滑拖动；页眉可打开快速设置）；进度以 `chapter_index=0`、`chapter_percent=页百分比` 同步；快速设置 → 设置 →「下载管理」列出全部下载记录，点按开始/续传、点两次「删除」删除、左右滑翻页，显示已完成总大小

## 仓库结构

```
CMakeLists.txt                      构建入口
cmake/toolchain-kindlepw2.cmake     armel 交叉编译工具链
src/main.c                          命令行入口（阅读器 / 探针 / 字体 / 自检）
src/reader.c                        阅读界面：排版、翻页、刷新策略、菜单/设置/书签/划线笔记
src/quickpanel.c, src/quickpanel.h  快速设置浮层与设置页（服务器 / 用户管理 / 自动休眠 / 关于本机 / 手动休眠）
src/login.c, src/login.h            全屏登录页（首次启动 / 切换账号）
src/power.c, src/power.h            休眠与唤醒：自动/手动/磁吸保护套休眠、画布备份恢复、空闲计时
src/pdf.c, src/pdf.h                内置 PDF 解析与灰度渲染（无第三方 PDF 库）
src/pdfview.c, src/pdfview.h        PDF 阅读界面（翻页 / 缩放 / 裁边 / 跳页 / 进度）
src/download.c, src/download.h      PDF 流式下载队列与 Range 断点续传（下载管理）
src/hw.c, src/hw.h                  背光、Wi-Fi 扫描/连接、电源与霍尔传感器、设备与存储查询（lipc / wpa_cli / sysfs）
src/ime.c, src/ime.h                屏内键盘 + 拼音候选（中/英、符号页）
src/pinyin_data.c, src/pinyin.h     拼音音节候选表（401 音节）
tools/gen_pinyin.ps1                从频率表 + pinyin-data 生成 pinyin_data.c
src/theme.c                         阅读主题：8bpp 灰度纸色/墨色/面板/分隔线
src/text.c                          断行与分页（不依赖字体，可单测）
src/font.c                          stb_truetype 封装、字形缓存、字体发现
src/ui.c                            画布与文字绘制
src/fb.c                            framebuffer 与 e-ink 波形
src/touch.c                         evdev 触摸 → 手势（等待分片驱动空闲计时）
src/screen.c                        framebuffer + 字体 + 触摸，全局只开一次
src/app.c                           书架 / 书库 / 书架管理 / 目录界面与主流程
src/net.c                           自写 HTTP/1.1 客户端（http only）
src/json.c                          小型 JSON 解析与转义
src/api.c                           登录 / 书架 / 目录 SSE / 章节 / 进度
src/cache.c                         离线缓存：章节 / 目录 / 书架 / 进度的落盘与读取
src/html.c                          章节 HTML 子集 → 段落文本
src/probe.c                         P0 探针（保留，用于换机/换固件）
src/config.c                        config.ini 读取与局部写回（[reader] / [server] / [device] auto_sleep 等）
src/stb_truetype.h                  单个头文件的 TrueType 实现（public domain）
tests/text_test.c                   断行回归测试（host 上跑，无需字体）
tests/font_test.c                   内置字体真的能栅格化中文（host 上跑）
tests/config_test.c                 config.ini 局部写回与 [device] auto_sleep，注释与服务器配置不丢（host 上跑）
tests/json_test.c                   JSON：CJK 转义、代理对、畸形输入
tests/html_test.c                   HTML → 段落：标签、实体、脚本、图片、纯文本
tests/http_test.c                   本机起真实 HTTP 服务：Content-Length / chunked / 204 / EOF / Range 断点下载
tests/pdf_test.c                    内置 PDF 引擎：形状 / 图片 / Flate / 旋转 / 扫描兜底 / 文本（host 上跑）
tests/api_test.c                    假服务端：登录 / 书架 / 书库 / 文件夹 / 笔记 / 章节 / 进度 / 401
tests/cache_test.c                  离线缓存读写往返、损坏文件当未命中（host 上跑）
package/                            KUAL 安装包素材
  sample.txt                        本地样张（首次启动复制到数据目录）
  fonts/wqy-microhei.ttc            内置中文 TrueType 字体（Apache-2.0，5 MB）
  extensions/lightreader/*.xml|json|sh
  config.ini.example
  INSTALL.txt
tools/download-build.ps1            取最新 CI 产物并解到 dist\
tools/fetch-sample.ps1              抓取真实 toc / chapter / progress 样本
.github/workflows/build.yml         CI：host 自检与单测 + 交叉编译 + 打包
docs/native-design.md               主设计：设备约束、模块、排版、刷新、里程碑
docs/install.md                     从 Windows 到 KPW3 的构建与安装
docs/jailbreak.md                   KPW3 越狱备忘（WinterBreak / LanguageBreak + KUAL）
docs/apk-analysis.md                APK / HarmonyOS 工程拆解、功能与 API 清单
docs/design.md                      备选方案（KOReader），仅作对照
```

## 当前进度（P1.0–P1.2 已实现；P2 全部功能 v0.8.3 已实现；v0.9.0 休眠与唤醒；v0.10.0 PDF 与下载管理）

> 离线缓存（P1.2）已实现但真机验收暂缓：此前无法在 Kindle 上开关 Wi-Fi；v0.8.2 快速设置已加入飞行模式与 Wi-Fi 开关，可按 docs/install.md 3.4 复测。

P0 已在真机验证：`result: ok`，framebuffer `1072x1448 / 8bpp / line_length=1088 / mxc_epdc_fb`，
触摸 `event1 = cyttsp4_mt`，坐标范围与屏幕一致（不需要坐标变换）。

- [x] 交叉编译链路 + CI（`kindlepw2`，soft-float；`readelf` 校验 ABI）
- [x] 探针程序与 `eips` 结果回显
- [x] KUAL 安装包、启动脚本（屏保抑制、FAT 执行位兜底）
- [x] **P1.0 阅读内核**：字体自动发现、中英混排断行、避头尾、两端对齐、分页、翻页、长按退出
- [x] **刷新策略**：翻页用 `GC16_FAST` 灰度快刷（`UPDATE_MODE_PARTIAL`），每 N 页一次 GC16 整屏全刷清残影（v0.6.1 修复：DU 会跳过非纯黑/纯白像素，主题灰阶下翻页画面不动）
- [x] **上机第一轮**：排版/分页/翻页/页眉页脚全部正常；但满屏方框。真因不是字体轮廓，
      而是候选扫描只认 `.ttf/.ttc`、48 个就停，固件里按字母序靠后的中文面根本没被看到，
      最后回退到西文字体。现已内置 `wqy-microhei.ttc`、扫 `.otf`、扫完整个目录，
      并改为“真的能栅格化”才算可用字体
- [x] **上机第二轮**：中文正常显示，排版正确；字号偏小偏挤（一行 46 字）→ 32px / 1.65
- [x] **上机第三轮反馈**：32px 仍偏小 → 默认 40px（一行约 24 字）
- [x] **v0.8.0 阅读交互**（2026-12-17）：页眉左侧章节名、右侧页码与阅读比例
      （自适应缩短：`页码/总页数 · 全书 N% · 本章 M%` → `页码/总页数 · 全书 N%` → `页码/总页数 · N%`）；
      页脚只保留翻页提示；取消长按目录，取消上下滑调字号；阅读菜单顶部新增返回图标直接回书架，
      「目录」按钮仍打开目录页
- [x] **屏幕独占**：真机第二轮翻页与主页/商城混图、局部刷新不完整 —— 启动器改为运行期间
      停掉 `lab126_gui`，每次整屏重写画布并在退出时恢复系统 UI（v0.6.1 起翻页刷新改为
      `GC16_FAST + PARTIAL`，只有每 N 页清残影用 `GC16 + UPDATE_MODE_FULL`）
- [x] host 单测：`ctest` 跑断行不变量（行不超宽、行首无标点、页码单调递增）+ 内置字体可渲染中文 + `config.ini` 只改一行
- [x] 上机确认 P1.0（第三轮）：40px 观感、翻页不糊、残影可接受
- [x] **P1.1 网络链路**（v0.3.0）：`config.ini` 登录 → 书架列表 → 目录 SSE（进度/完成/错误）
      → 章节按 `href` 或 `start/end` 拉取 → HTML 转段落 → 分页阅读 → 进度回写
- [x] **P1.1 进度**（v0.4.1 修复）：`chapter_percent` 按 App 单位写成 **0..100 的百分数**
      （一位小数，服务端真实数据如 `77.3`；v0.4.0 误写成 0..1 小数，其它端会落到章首）；
      翻页 3 秒防抖 `POST /api/books/{id}/progress`，切章与退出带 `"force":true`、清空
      `anchor_text`；服务端 30 秒内会把正常保存限流为 HTTP 200 + `{"saved":false,...}`，
      客户端解析 `saved` 字段，被限流/失败时记 `pending` 并按服务端 `next_save_in` 重试
- [x] **P1.1 导航**（v0.8.0 调整）：书架点书 → **直接进入当前进度页**（不再先停目录）；
      阅读页右翻到章末自动进下一章，左翻到章首自动退上一章；阅读菜单「目录」进目录页
      （目录页点章节跳转、点顶部回书架），菜单「关闭」直接回书架（v0.8.1 起无返回图标）
- [x] **P1.1 网络实现**：自写 HTTP/1.1（`getaddrinfo`、自管连接超时、Content-Length、
      chunked、SSE 行解析）、严格 JSON、URL 编码；HTTPS 会明确报错，待后续移植 TLS
- [ ] 上机复验 P1.1（v0.4.1）：真实服务器登录/书架/章节、翻页流畅；手机端读一段后 Kindle
      打开同书直接落到同一页附近；Kindle 读到另一页退出，手机端下拉/重进能看到新进度与百分比
- [x] **P1.2 离线缓存**（v0.4.0）：书架、目录、章节、进度写入
      `/mnt/us/lightreader/cache/`（先写 `.tmp` 再改名）；已读章节不再联网，
      断网启动直接读书架缓存，阅读页页眉与书架标注「离线」，进度先进本地再尝试回写服务端；
      离线/限流的进度带 `pending` 标记，恢复联网后自动 `force` 回写；阅读页左右翻章失败时
      提示后自动恢复当前页。写坏的 JSON 或残留 `.tmp` 不会被当成数据
- [ ] 上机复验 P1.2：联网读几章后开飞行模式重启，仍能从书架进书、进已读章节、翻页；
      未缓存章节给出「离线，本章尚未缓存」并停在原页；恢复网络后点书架右上「刷新」重新联网，
      手机端能看到离线期间读到的最新进度（暂缓：当前无法切换 Wi-Fi）
- [x] **P2 v0.5.0 阅读菜单**（v0.7.0 扩为 2×4，v0.8.1 去返回图标，v0.8.3 后修正触发区）：
      阅读页只有点屏幕中央区域（横向中间 20% 且纵向中间 50%）才打开菜单，页眉整条归快速设置
      （目录、添加书签、书签列表、笔记列表、文本选择、排版设置、主题、关闭；「关闭」直接回书架）；
      点菜单外区域关闭，长按关闭菜单/返回
- [x] **P2 v0.5.0 主题**（v0.5.0）：墨水屏耗电主要来自刷新而非底色，只保留 3 套实用配色
      `light`（简白）/ `sepia`（羊皮纸）/ `dark`（夜间），映射到 8bpp 纸色/墨色/面板/分隔灰；
      旧配置里的 `warm`/`apricot` 归到 `sepia`，`night`/`slate`/`coffee` 归到 `dark`，
      其余浅色与 `e_ink`/`paper` 归到 `light`；菜单「主题」点一下切下一个，立即重排重绘并写回 `config.ini`
- [x] **P2 v0.5.0 排版设置**（v0.8.0 重设计）：独立小号 UI 字体（36px），顶栏返回箭头 + 标题，7 行
      字体 / 字号（±4px, 24..72）/ 行距（±0.05）/ 左右边距（±4px）/ 上下边距（±4px）/ 对齐 / 主题，
      每行带 `<`/`>` 或 `-`/`+` 按钮与分隔线，底部「完成」；所有修改即时重排、保存书签锚点页位置并写回
      `config.ini` 的 7 个 `[reader]` 键（新增 `font` 字体路径），注释/账号/其他键保持原样；
      字体行循环选择所有能渲染中文的已发现字体（含当前字体，最多 32 个）
- [x] **P2 v0.5.0 书签**（v0.5.0）：菜单/书签页「添加」把当前页起始文本截成 `text_preview`（≤100 字符，UTF-8 安全）、
      `anchor_text`（≤30 字符）、当前章节/百分比提交 `POST /api/books/{id}/bookmarks`；书签列表支持左右滑翻页、
      点书签跳转到对应章节+百分比、管理模式行内删除（`DELETE /api/bookmarks/{id}`）；列表与添加/删除结果写入
      `cache/books/<id>/bookmarks.json`，联网失败或离线时回退缓存并提示，离线时明确禁止添加/删除
- [x] **P2 v0.6.0 封面与插图**（v0.6.0）：内置 `stb_image`（JPEG/PNG/GIF/BMP，`STBI_NO_STDIO`），
      解码为 8bpp 灰度 + 可选 alpha，面积平均缩放；书架每本一张 3:4 缩略图（随字号放大，96×120 起），
      先出列表再补图（第二遍局部刷新），失败的封面不反复重试；章节里的 `<img>` 变成独占一页的插图，
      按列宽等比缩放并垂直居中，透明 PNG 与主题纸色混合；原始压缩字节缓存在
      `cache/books/<id>/cover.img` 与 `img_<fnv32>.bin`，离线可看已读过的图；图片地址规则与 App 一致
      （`/` 开头直接用，相对路径走 `/api/books/{id}/image?path=`，外部 `http(s)://` 跳过）
- [x] **v0.8.1 菜单与页脚调整**（2026-12-18）：阅读菜单「关闭」改为直接回书架，删除菜单左上角返回图标；
      所有界面取消页脚（阅读页、书签、笔记、目录、排版设置提示、书架、封面墙、书架管理、书架文件夹、书库、选择菜单），
      正文/列表向下延伸到下边距以回收空间；书架右上新增「刷新」按钮（兼离线重连），
      书库右上新增「排序」按钮（替代原页脚排序点击），选择菜单页码移入标题栏
- [x] **P2 v0.6.0 状态栏**（v0.8.0）：阅读页页眉右侧显示页码与全书/本章阅读比例，宽度不足时自动缩短；
      v0.8.1 起取消页脚
- [x] **v0.6.1 翻页修复**：主题纸色/墨色是灰阶，DU 波形只画纯黑/纯白像素，导致阅读页翻页
      日志和进度都前进但屏幕画面不动；翻页改为 `GC16_FAST + PARTIAL`，并修正 PW3 的
      `mxcfb_update_data` 字段布局与等待刷新完成 ioctl
- [x] **P2 v0.6.0 书架分类**（v0.6.0）：`GET /api/books/bookshelf/folders` 有数据时，点书架标题循环
      全部 → 文件夹 1 → 文件夹 2 → 全部；服务端没有文件夹接口时静默退化为「全部」。
      书架/目录改用当前主题配色（纸底、墨色、面板灰），不再固定白底黑字
- [x] **P2 v0.7.0 屏内键盘与拼音**（v0.7.0）：`src/ime.c` 完整屏内输入（文本框 6 行可见、4 行键盘、
      中/英切换、符号页、拼音候选 9 个/页可翻页、空格选首候选、退格/清空/取消/确定、长按取消）；
      拼音表 `src/pinyin_data.c` 由 `tools/gen_pinyin.ps1` 从 6763 常用字频率序 + 3500 常用字集 +
      pinyin-data 多音字生成（401 音节、按频率排序），自带字体关闭后不改阅读器字体
- [x] **P2 v0.7.0 书库**（v0.7.0）：书架头部新增「书库」「管理」；书库分「个人」「公共」——
      个人书库按文件夹浏览（进入/上级/新建/重命名/删除文件夹，书籍阅读/移动/加入或移出书架/删除），
      公共书库按库 → 子目录浏览、右上「排序」循环 5 种、列表滑到底自动加载下一页；
      「搜索」用屏内键盘输入关键字，结果按服务端 `search` 过滤；离线时书库不可用并提示
- [x] **P2 v0.7.0 书架管理**（v0.7.0）：勾选多本后「移动」到书架文件夹（或根目录）、「移出」书架（带确认）、
      「文件夹」管理书架文件夹（新建/重命名/删除）；工具栏「封面墙/列表显示」切换 3 列封面墙与
      带缩略图列表；操作后静默刷新书架并保留当前文件夹筛选
- [x] **v0.7.1 真机反馈修复**：书库页不再每 500ms 重复整屏刷新（只在操作/翻页后重绘）；
      文本选择操作栏改成两行（高亮/下划线/波浪线 + 写笔记/取消），大字号下按钮不再截断；
      书架列表与封面墙书名改用小一号字体（阅读字号的 3/4）并最多折两行显示
- [x] **P2 v0.7.0 划线与笔记**（v0.7.0）：阅读菜单扩为 2×4（目录 / 添加书签 / 书签列表 / 笔记列表 /
      文本选择 / 排版设置 / 主题 / 关闭）；文本选择模式点选起止字吸附到字符，底部操作栏
      高亮 / 下划线 / 波浪线 / 写笔记 / 取消；写笔记调屏内键盘；正文按笔记绘制高亮底带、下划线、
      波浪点线，选区另有底色；笔记列表（选文字/管理/删除/左右翻页/点笔记进编辑页）与笔记编辑页
      （改样式循环 高亮→下划线→波浪线、编辑笔记、删除、返回）；`range_start` 用 App 的
      「去空白扁平文本中之前不重叠出现次数」算法定位，多音/重复文本与 App 对齐；整本笔记缓存到
      `cache/books/<id>/notes.json`，离线只读，401 自动重登重试一次
- [x] **v0.8.0 排版设置与字体选择**（2026-12-17）：`lr_font_cjk_list()` 懒加载扫描所有可渲染中文的
      字体（含 `lightreader/fonts`、`/mnt/us/fonts`、系统字体与当前字体，最多 32 个，常见字体内置短名如
      「文泉驿微米黑」）；设置页固定 36px UI 字体独立于阅读字号，切换字体后重开阅读字体与 UI 字体、
      立即重排并写回 `config.ini` 的 `font` 键
- [x] **v0.8.2 快速设置与系统设置**（2026-12-18，v0.8.3 后修正亮色与入口）：任意界面
      （登录页与屏内键盘除外）点顶部 48px（顶部下滑也可）或阅读页页眉整条弹出亮色「快速设置」浮层
      （浅灰面板 + 白色卡片 + 深色边框区分页面/卡片边界），关闭时恢复底层画布（底层页面无需重绘）：
      飞行模式卡片是唯一无线开关（`lipc-set-prop com.lab126.wifid enable` / 读回）；开启后 Wi-Fi 卡片
      显示「飞行模式已开启」且不可进入；Wi-Fi 卡片显示「已连接 · SSID」/「未连接 · 点击选择网络」，
      点按总是进入网络列表（最多 5 个，按信号强度排序；扫描失败时留在列表页显示失败提示并可点
      「刷新列表」重试；点开放网络直接连，加密网络弹屏内键盘输密码；`wpa_cli -i wlan0` 为主，
      扫描会等待结果后重试，状态/开关回退 lipc），面板底部显示连接中/成功/失败原因；
      亮度卡片显示 `当前 / 上限`，`-`/`+` 每次 ±1，点按或左右拖滑条直接设值
      （`lipc-set-prop com.lab126.powerd flIntensity`，上限 `flMaxIntensity`，无 lipc 回退
      `/sys/class/backlight/max77696-bl/brightness`）；「同步」重新登录并补推 pending 进度；
      「设置」进入设置页：服务器设置（屏内键盘改 `[server] url`，校验格式并拒绝 `https://`，保存后自动
      重新登录并刷新书架）、用户管理（当前账号 + 「切换账号」）、关于本机（设备名称/型号/固件/脱敏
      序列号 + 存储用量进度条：已用/总量/百分比/可用空间/轻阅读缓存/其他数据）；`src/hw.c` 硬件访问
      全部 best-effort（工具缺失时回退 sysfs/文件或报告原因，不阻塞 UI）；`src/touch.c` 新增全局手势
      过滤器 `lr_touch_set_filter` 与原始等待 `lr_touch_wait_raw`，`src/ui.c` 新增抗锯齿圆
      `lr_canvas_fill_circle`；书库/书架文件夹行尾「选项」按钮改为三点图标（命中区域不变）
- [x] **v0.8.3 登录页与切换账号**（2026-12-18）：`src/login.c` 全屏登录页（标题「登录」，服务器地址 /
      用户名 / 密码三个输入框 + 「登录」按钮，密码掩码 `*`，无底部提示文字），输入框用屏内键盘编辑
      （取消保留原值）；启动时缺 `url`/`username`/`password` 或保存的 `url` 无效则显示登录页
      （`url` 留空仍回退本地 `sample.txt`）；服务器地址未写协议自动补 `http://`，`https://` 提示不支持；
      点「登录」先校验三项非空并调 `/api/auth/login`，成功后把三键写回 `config.ini [server]`（保留
      注释与其他键），直接用返回 token 进入书架（跳过重复登录）；配置完整时启动自动登录；
      快速设置 → 设置 → 用户管理 →「切换账号」弹出登录页（标题「切换账号」，预填服务器地址，
      用户名/密码留空，带「返回」按钮且长按可取消），成功后保存新账号、重新连接，取消则不改动原账号
- [x] **v0.9.0 休眠与唤醒**（2026-12-19）：`src/power.c` / `src/power.h` 新增全局电源管理，
  `src/hw.c` 封装 `powerd`（`state` / `preventScreenSaver` / `powerButton`）、霍尔传感器
  （`wario_hall0/hall_enable`、`hall_detect`）与电源键发现（扫描 `/dev/input/event*` 找带
  `KEY_POWER` 且非触摸的节点，`lr_hw_powerkey_find()`）；自动休眠默认 5 分钟无触摸
  （`[device] auto_sleep`，0 关闭，快速设置 → 设置 →「自动休眠」循环切换并写回）；**手动休眠与唤醒
  直接使用 Kindle 电源键**（`power.c` 非阻塞读取电源键 evdev，按下 `KEY_POWER` 即进入休眠，休眠中
  再按一次唤醒；快速设置面板不添加休眠按钮）；合上磁吸保护套（启动时记录开盖基线，`hall_detect`
  稳定变化并去抖）自动休眠；休眠时备份当前画布、画休眠页并整屏刷新，临时清 `preventScreenSaver`
  后请求挂起；电源键 / 开盖 / 触摸唤醒后恢复原画布、整屏刷新、恢复 `preventScreenSaver` 并丢弃
  唤醒触摸与唤醒那一下电源键事件；触摸与无触摸等待、长延时均按 250ms 分片驱动空闲计时、电源键与
  霍尔采样（`lr_touch_drain()` 新增）；`config.ini` 示例补 `auto_sleep = 300`
- [x] **v0.10.0 PDF 与下载管理**（2026-12-19，P3 起步）：`src/pdf.c` / `src/pdf.h` 自研轻量 PDF
  解析/渲染引擎（不链接第三方库，详见上节特性）；`src/download.c` / `src/download.h` 与
  `lr_http_download()` 实现 Range 断点续传下载、`.part` 文件与 `pdf.json` 队列记录，并新增
  `tests/pdf_test.c` 与 `tests/http_test.c` 下载用例；`src/pdfview.c` / `src/pdfview.h` 提供 PDF
  阅读界面（翻页、适合页面/适合宽度、上下拖动、自动裁边、跳页、进度同步）；`src/app.c` 在打开
  `format=pdf` 的书时自动下载并进入 PDF 阅读，新增全屏「下载管理」页并挂到快速设置 → 设置；
  `README`/`install`/`native-design`/`INSTALL.txt` 同步说明（原计划的 MuPDF 改为内置引擎，
  二进制仍只依赖 libc + libm）

## 怎么开始

1. 一条命令取最新构建并解到 `dist\`：

   ```powershell
   powershell -ExecutionPolicy Bypass -File tools\download-build.ps1
   ```

   把 `dist\extensions\` 拷进 Kindle 根目录（覆盖旧版本即可），详见 [docs/install.md](docs/install.md)。
   已有 `config.ini` 不会被覆盖：把 `[reader]` 的 `font_size` 改成 40（其余保持原样），
   或者进阅读器 → 菜单 → 排版设置里调好，程序会自己写回那一行。
2. 首次启动如果 `config.ini` 里还没有账号密码（示例配置默认只填了 `url`），会先显示登录页：
   用屏内键盘填服务器地址（`http://192.168.32.10:58082`，可省略 `http://`，暂不支持 `https`）、用户名、密码，
   登录成功后自动写回 `/mnt/us/lightreader/config.ini` 的 `[server]`，以后启动自动登录。
   也可以提前用 USB 编辑 `config.ini` 填好 `[server]` 三键（`url` 也留空则回退本地模式，直接读 `sample.txt`）。
   然后在 Kindle 上依次运行 KUAL 里的「接口自检（显示日志）」和「打开书架 / 阅读器」：
   - 自检会把服务器、登录、书架、目录、章节的结果写进
     **`/mnt/us/lightreader/logs/app.log`** 并显示在屏幕上（`eips` 只能显示 ASCII，
     中文标题会丢，但 id/百分比/错误码都在）；
   - 书架：点书打开；左右滑翻页；点标题在「全部 / 各文件夹」间切换；右上「书库」进个人/公共书库（搜索、排序、新建/管理文件夹、书籍操作），「管理」勾选后移动/移出书架/管理文件夹/切换封面墙，右上「刷新」刷新书架（离线时兼重连）；长按退出。
   - 快速设置：任意界面点顶部 48px、阅读页点页眉整条弹出亮色面板（白色卡片 + 深色边框）：飞行模式（唯一无线开关）/ Wi-Fi 状态卡片（进入网络列表，扫描失败也在页内提示并可刷新重试；加密网络用屏内键盘输密码）/ 亮度（`-`/`+` 或滑条）/ 同步（重新登录并补推 pending 进度）/ 设置（服务器设置、用户管理 → 切换账号、自动休眠：关闭/1/5/10/30 分钟、下载管理、关于本机：设备信息与存储用量）；点「收起」、面板外、顶部或长按关闭，关闭后可再次从顶部/页眉打开。
   - PDF 与下载管理（v0.10.0）：书架里打开 `format=pdf` 的书时若尚未下载，会先显示下载进度（支持断点续传，中断后重开继续），完成后直接进入 PDF 阅读。PDF 页面：左右三分之一或左右滑翻页；点中央打开菜单可切换 适合页面 / 适合宽度、开关「裁边」自动去白边、跳页（输入页码）或关闭；适合宽度且页面高于屏幕时上下滑拖动；点页眉（顶部 72px）打开快速设置。快速设置 → 设置 →「下载管理」可查看所有下载记录，点条目开始/续传，点两次「删除」确认删除，左右滑翻页；已完成的 PDF 保存在 `cache/books/<id>/book.pdf`，离线也能打开。
   - 休眠与唤醒（v0.9.0）：默认 5 分钟无触摸自动休眠（可在 快速设置 → 设置 → 自动休眠 修改或关闭，`config.ini [device] auto_sleep`）；**按一下 Kindle 电源键手动休眠，再按一下唤醒**（快速设置面板没有休眠按钮）；合上磁吸保护套自动休眠；按电源键、触摸（未真正挂起时）或打开保护套唤醒，唤醒后回到休眠前的画面（面板若开着也原样恢复）并继续操作。
3. 书架点书直接进入上次进度页（按 App 的 `chapter_index + chapter_percent` 还原）。
   插图在章节里独占一页；封面与插图首次联网时下载并缓存，之后离线可看。
   阅读页：页眉右侧显示页码、全书与本章阅读比例；点左右/左右滑翻页，章末自动进下一章；点屏幕中央区域（横向中间 20% 且纵向中间 50%）打开阅读菜单，点页眉整条打开快速设置；长按页面不触发返回，上下滑也不改字号。
   菜单（2×4）：目录 / 添加书签 / 书签列表 / 笔记列表 / 文本选择 / 排版设置 / 主题 / 关闭（「关闭」直接回书架）。
   排版设置：顶部返回箭头 + 标题，7 行 字体 / 字号 / 行距 / 左右边距 / 上下边距 / 对齐 / 主题，每行 `<`/`>` 或 `-`/`+` 即时生效并写回 `config.ini`；底部 `完成` 返回（顶栏返回箭头或长按也可返回）；字体行循环选择已发现的中文字体。
   书签页：`添加` 记录当前页；点书签跳转；左右滑翻页；`管理` 后点行内 `删除`；长按返回阅读页。
   文本选择：点字选起点，再点另一字扩展（点选区内重选）；`高亮/下划线/波浪线` 立即保存，`写笔记` 打开屏内键盘；`取消` 或长按退出。
   笔记列表：`选文字` 进入选择模式，点笔记进编辑页（改样式/编辑笔记/删除/返回），`管理` 后点行删除；左右滑翻页，长按返回。
   目录页：点章节进入；左右滑翻页；点顶部或长按回书架。
   屏内键盘：上方文本框 6 行可见，候选条 9 个/页（`<`/`>` 翻页），4 行键盘；`中/英` 切换、`符号` 页、`空格`（有拼音候选时选第一个）、`退格`、`清空`、`取消`、`确定`；长按取消。
   登录页（v0.8.3）：首次启动缺少账号信息时全屏显示；服务器地址 / 用户名 / 密码（掩码）用屏内键盘编辑；登录成功后保存并进入书架。切换账号在 快速设置 → 设置 → 用户管理 →「切换账号」（标题「切换账号」，可「返回」或长按取消，取消不改原账号）。
   休眠与唤醒（v0.9.0）：自动休眠（默认 5 分钟，可在设置里关或改 1/5/10/30 分钟）、按一下 Kindle 电源键（手动休眠/唤醒）、合上磁吸保护套都会休眠；休眠画面显示「已休眠」与时间，再按一下电源键或打开保护套唤醒（未真正挂起时点屏幕也可唤醒），唤醒后恢复原画面。
4. P1.1 的验收标准是「打开一本书 → 连续读 30 分钟 → 退出重进回到原页，且手机端进度一致；
   手机端改进度后，Kindle 重新打开同一本书也落在新进度附近」。
   若要在电脑上核对，可继续用真实样本：

   ```powershell
   powershell -ExecutionPolicy Bypass -File tools\fetch-sample.ps1 `
       -Server http://192.168.32.10:58082 -User yourname
   ```

   产出 `docs\samples\<bookId>\`：`toc.json`、`chapter0.html`、`progress.json`。

## 里程碑

| 阶段 | 内容 | 估算 |
| --- | --- | --- |
| P0 | 工具链、探针、KUAL 打包 | ✅ 真机通过 |
| P1.0 | 本地文本：字体、断行、分页、翻页、刷新 | ✅ 真机三轮（40px 观感待确认） |
| P1.1 | 登录、书架、目录、章节 HTML、进度与直达进度页 | 🟡 v0.4.1 修复待复验 |
| P1.2 | 章节/目录/书架/进度缓存、离线阅读 | 🟡 已实现，待真机复验（暂缓） |
| P2 | 书库/搜索、封面图片、主题排版、书签、文件夹管理、书架管理、划线与笔记、屏内键盘、字体选择、快速设置、登录页/切换账号、休眠/唤醒 | ✅ v0.9.0 实现，待真机验收 |
| P3 | PDF、下载管理、阅读统计、笔记同步、可选开机直达 | 🟡 v0.10.0 已实现 PDF（内置引擎）与下载管理，待真机验收 |
| P4 | 开机直达（可选，含恢复脚本） | 1 周 |

详细设计见 [docs/native-design.md](docs/native-design.md)。
