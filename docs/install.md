# 从 Windows 到 KPW3：构建与安装

本文对应已确定的条件：**KPW3 + Windows 开发 + GitHub Actions 交叉编译 + 先与原生系统共存（KUAL 启动）**。

---

## 0. 前置条件（只需一次）

| 项 | 要求 | 怎么确认 |
| --- | --- | --- |
| 机型 | Kindle Paperwhite 3（KPW3，第 7 代） | 设置 → 设备选项 → 设备信息 |
| 固件 | ≤ 5.16.2.1.1 | 同上；KPW3 最终版就是 5.16.2.1.1 |
| 越狱 | 已越狱 | 能装 KUAL 即已越狱 |
| KUAL | 已安装 | 书库里能看到 KUAL 图标 |
| 服务器 | 局域网内可访问的轻阅读服务 | 电脑浏览器能打开登录页 |

越狱与 KUAL 的安装步骤整理在 [jailbreak.md](jailbreak.md)。KPW3 的 5.16.2.1.1 可用 LanguageBreak / WinterBreak 一类方案，具体步骤与支持范围以 kindlemodding.org 当次说明为准；**越狱前先备份**，KPW3 固件已停更，没有官方恢复渠道。

---

## 1. 构建：Windows 上不需要装编译器

仓库已带 `.github/workflows/build.yml`，用 KOReader 官方的 `koxtoolchain` 预编译工具链（`kindlepw2`，对应 armel/soft-float），在 GitHub 的 Ubuntu 机器上交叉编译。

### 1.1 推到 GitHub

```powershell
cd F:\opencode\kindle
git init
git add .
git commit -m "lightreader: P0 bring-up"
git branch -M main
git remote add origin https://github.com/<你>/<仓库>.git
git push -u origin main
```

> 仓库里 `.ref_apk/` 已加入 `.gitignore`，不会上传 600 MB 的 APK 解包内容。

### 1.2 取产物

一条命令版（推荐）：

```powershell
powershell -ExecutionPolicy Bypass -File tools\download-build.ps1
```

它会找最近一次成功的 `build-kindle`，下载 artifact，解到 `dist\`，然后列出一份可直接拷进 Kindle 的文件清单。
要指定某次提交：`-Sha 2d5a9a0`；要解到别处：`-Out G:\`（直接解到 Kindle 盘符，见 §2.1）。
下载 artifact 需要 token，脚本会自动从 `git` 的凭据里取（也就是 `git push` 用的那个）。

手动版：

1. 打开仓库 → **Actions** → `build-kindle`。
2. 等 `host`（本机编译自检）和 `kindle`（交叉编译）都变绿。
3. 页面底部 **Artifacts** → 下载 `lightreader-kindlepw2.zip`。
4. 解压得到 `lightreader-kindlepw2-<sha>.tar.gz`。

### 1.3 本地验证产物（可选）

Windows 自带 `tar`，可以先看包内结构：

```powershell
tar -tzf .\lightreader-kindlepw2-xxxxxxxx.tar.gz
```

应当看到：

```
./extensions/lightreader/config.xml
./extensions/lightreader/menu.json
./extensions/lightreader/lightreader.sh
./extensions/lightreader/probe.sh
./extensions/lightreader/fonts.sh
./extensions/lightreader/showfile.sh
./extensions/lightreader/sample.txt
./extensions/lightreader/bin/lightreader
./extensions/lightreader/INSTALL.txt
./extensions/lightreader/config.ini.example
...
```

CI 里还会打印 `file` 与 `readelf` 结果，用于确认产物是 **ARM、soft-float**：

```
ELF 32-bit LSB executable, ARM, EABI5 version 1 (SYSV), dynamically linked ...
```

如果出现 `Tag_ABI_VFP_args: VFP registers`，说明用错了硬浮点工具链（应用 `kindlepw2`，不是 `kindlehf`）。

---

## 2. 安装到 Kindle

### 2.1 解包到 U 盘

Kindle 用 USB 连电脑后会挂载成一个盘符（假设 `E:\`）。最省事的方式是让脚本直接解到盘符：

```powershell
powershell -ExecutionPolicy Bypass -File tools\download-build.ps1 -Out E:\
```

或者先解到 `dist\`（默认），再复制：

```powershell
New-Item -ItemType Directory -Force "E:\extensions" | Out-Null
Copy-Item "dist\extensions\*" -Destination "E:\extensions\" -Recurse -Force
```

结果：

```
E:\extensions\lightreader\
    config.xml
    menu.json
    lightreader.sh
    probe.sh
    fonts.sh
    showfile.sh
    sample.txt
    config.ini.example
    INSTALL.txt
    bin\lightreader
```

### 2.2 建数据目录与配置

首次启动时程序会自动把 `sample.txt` 和 `config.ini.example` 复制到 `/mnt/us/lightreader/`，也可以手动提前放好：

```powershell
New-Item -ItemType Directory -Force "E:\lightreader\logs" | Out-Null
Copy-Item "E:\extensions\lightreader\config.ini.example" "E:\lightreader\config.ini"
notepad "E:\lightreader\config.ini"
```

`[reader]` 段可以调字号与行距；`font` 留空表示自动挑一个带中文的 TrueType 字体。
`[device]` 段的 `auto_sleep` 是自动休眠秒数（v0.9.0 起，默认 `300` 即 5 分钟，`0` 关闭；也可在设备上的
快速设置 → 设置 →「自动休眠」循环切换并自动写回）。`touch_device` / `flip_touch` 也在这个段里。
**配置的正式位置永远是 `/mnt/us/lightreader/config.ini`**，不是扩展目录里的那份。
第一次启动时，如果你把改好的 `config.ini` 放在 `E:\extensions\lightreader\`（挨着 `.example` 的地方），
程序会优先用它初始化数据目录；之后只认数据目录那一份。
`[server]` 的 `url` / `username` / `password`：v0.8.3 起 `url` 有值而 `username`/`password` 为空时
（`config.ini.example` 默认就是这种状态），首次启动会直接显示登录页，用屏内键盘填好三项并登录成功后
自动把三键写回 `config.ini`，之后启动自动登录、不再询问。仍可提前用 USB 填好这三个键（或只填 `url`，
到设备上再输入账号密码）。`url` 用局域网 IP（`http://192.168.32.10:58082`），不要写 `lr.local`——
Kindle 的 DNS 可能解析不了；只支持 `http://`，`https://` 会在登录页提示不支持。若把 `url` 也留空，
则按本地模式打开 `sample.txt`（`lightreader --local` 同效）。

### 2.3 安全弹出

Windows 任务栏“安全删除硬件”后拔线。**不要直接拔**，否则 `.sh` 可能被写坏。

### 2.4 运行

KUAL → 轻阅读：

| 菜单项 | 作用 |
| --- | --- |
| 打开书架 / 阅读器 | 未保存登录信息时先显示登录页（填好并登录后自动保存 `[server]`，以后自动登录）→ 书架 → 点书直接进入当前进度页；PDF 书（`format=pdf`）未下载时先显示下载进度并支持断点续传，完成后进入 PDF 阅读；阅读菜单「目录」进目录页、「关闭」直接回书架（v0.8.1 起无返回图标）；任意界面点顶部 48px、阅读页点页眉整条打开快速设置（PDF 页为顶部 72px）；断网时读离线缓存；`[server] url` 留空时回退到本地 `sample.txt` |
| 接口自检（显示日志） | `lightreader --api`：登录、书架、目录、章节各走一遍，结果写日志并显示 20 秒 |
| 设备探针（写入日志） | 跑探针，写 `probe.txt`，并把前 22 行直接画到屏幕上 |
| 字体列表（写入日志） | 列出可用的 TrueType 字体与自动选中的那一个，写 `fonts.txt` |
| 清空缓存 | 删 `cache/*`（含已下载 PDF 与断点）和 `state.db` |

---

## 3. 验收标准

### 3.1 P0：设备探针

“设备探针”画到屏幕上的内容应包含：

```
lightreader 0.1.0
kernel: Linux 3.0.35-lab126 armv7l
fb: 1072x1448, 8bpp, line_length=1088, id=mxc_epdc_fb
fb: rotate=3, grayscale=16, smem_len=6782976
input: /dev/input/event1 name="..." abs=1 mt=1
input: /dev/input/event1 x=[0..1071] y=[0..1447]
result: ok
```

| 现象 | 含义 | 处理 |
| --- | --- | --- |
| `fb: open /dev/fb0 failed: Permission denied` | 不是 root | 通过 KUAL 启动，不要用其它方式 |
| `fb: ... failed: Invalid argument` | framebuffer 驱动/ABI 不符 | 确认用 `kindlepw2` 工具链重编 |
| 屏幕无显示但日志有内容 | `eips` 不可用或被占用 | 退出阅读器/关闭屏保后重试；或改看 `probe.txt` |
| `no touch device found` | 触摸设备编号不同 | 把 `probe.txt` 发我，按实际设备改探测范围 |
| `Syntax error: "..." unexpected` | `.sh` 被存成 CRLF | 用仓库里的包（CI 已做 `sed 's/\r$//'`），不要用记事本另存 |

### 3.2 P1.0：本地文本阅读

> 升级提示：`config.ini` 只生成一次，不会被新包覆盖。若你已运行过旧版本，
> 把 `/mnt/us/lightreader/config.ini` 里 `[reader]` 的 `font_size` 改成 40
> （或删掉整个文件让它按新默认重建，服务器账号信息会一起丢）。更省事的是
> 进阅读器 → 点屏幕中央区域打开菜单 →「排版设置」里调好字号，会自动写回 `config.ini`。

先跑「字体列表」，屏幕（以及 `/mnt/us/lightreader/logs/fonts.txt`）第一行应当是：

```
pick: wqy-microhei.ttc
```

下面的 `font:` 行给出每个候选的真实能力，`cjk=1` 表示**真的能栅格化**中文，
`(unrenderable)` 表示有该字码但画不出位图：

```
font: wqy-microhei.ttc 5056k latin=1 cjk=1
font: CJKFont.otf 12000k latin=1 cjk=0 (unrenderable)
dir: /usr/java/lib/fonts yes
```

若 `pick: none`，说明连内置字体都没找到（包没解全，或 `assets/fonts/` 被误删）；
重新解压安装包即可。想换字体就放一个中文 `.ttf`/`.ttc`/`.otf` 到 `/mnt/us/lightreader/fonts/`，
它会被优先选中；也可以在 `config.ini` 里用 `font = 完整路径` 指定。固件自带的中文面
如果排在候选 48 个之后（真机第一轮就是这样漏掉的），现在会把整个目录扫完再找。

再跑「打开书架 / 阅读器」（`[server]` 留空时它会自动回退到本地文本模式），应当看到 `sample.txt` 的中文样张：

| 检查项 | 期望 | 不符合时 |
| --- | --- | --- |
| 文字出现 | 中文正常、没有方框（缺字） | 字体问题，看 `fonts.txt` |
| 字号 | 一行约 24 字，读数一米内不费劲 | 进阅读器 → 菜单 → 排版设置，或改 `config.ini` 的 `font_size` |
| 调字号 | 排版设置里 `字号` 行 `-`/`+` 每次 4px，页位置不跳回开头 | 看 `app.log` 的 `reader: style` 行 |
| 首屏速度 | 第一页略慢（逐字栅格化并缓存），之后翻页更快 | 属正常；若每页都慢请看 `app.log` |
| 断行 | 行末对齐（段末一行除外），行首不出现 `。，、）」` | 把该页截图/拍照发我 |
| 翻页 | 点右侧 2/5 前进、左侧 2/5 后退、点屏幕中央区域（横向中间 20% 且纵向中间 50%）打开菜单，响应 < 1 秒 | 看 `app.log` 里的 `touch:` 行 |
| 整屏替换 | 新页覆盖整屏，不会残留上一页/主页/商城的任何部分 | 看 `app.log` 是否有 `gui: stopped lab126_gui` |
| 残影 | 每 8 页整屏闪一下（清残影），其余翻页无闪烁 | 调 `full_refresh_every` |
| 退出 | 打开菜单点「关闭」，清成白屏后回到书架/主页 | 侧键强制退出，日志会留着 |

启动器会在阅读器运行期间停掉 Kindle 的 UI 任务（`lab126_gui`），退出时再启动：
否则框架会继续往 framebuffer 里画主页/商城，翻页时两张图混在一起，它占用的顶部
状态栏也永远不会被局部刷新覆盖。停掉后屏幕会先黑一下，再出现书页；退出后回到主页，
需要重新进 KUAL。`app.log` 里应有：

```
gui: stopped lab126_gui
fb: 1072x1448 8bpp line_length=1088 id=mxc_epdc_fb
...
gui: started lab126_gui
```

如果 `gui:` 行显示失败（或没有），把日志发我：那说明该固件的任务名不同，需要换一种
拿屏方式。

`app.log` 里每一步都有记录，例如：

```
fb: 1072x1448 8bpp line_length=1088 id=mxc_epdc_fb
screen: font=/mnt/us/extensions/lightreader/assets/fonts/wqy-microhei.ttc size=40 touch=1
app: login ok
app: shelf has 12 books
api: toc 305 entries, format=epub
reader: chapter 12 "第三章 雨夜" 51234 bytes, 2100 lines, 88 pages
reader: progress chapter=12 page=7 (4.2% of book)
```

### 3.3 P1.1：联网阅读

先在 `/mnt/us/lightreader/config.ini` 填好 `[server]`（`url` 形如
`http://192.168.32.10:58082`，只支持 `http://`），然后：

1. KUAL →「接口自检（显示日志）」。屏幕上应依次出现 `api: login pass=... user=...`、
   `net: 200 ... POST /api/auth/login`、`api: login ok`、`api: shelf has N book(s)`、
   `api: toc ... chapter(s)`、`api: chapter 0 is ... bytes of html`，20 秒后回到 KUAL。
   **屏幕只画本次运行的最后 30 行、每行截到 42 列、只保留 ASCII**（中文会消失），
   完整日志在 `/mnt/us/lightreader/logs/app.log`——USB 连接后在电脑上打开
   `E:\lightreader\logs\app.log`（盘符以实际为准）即可，不必拍照。
   本次运行单独一份：`/mnt/us/lightreader/logs/last-run.log`。
2. KUAL →「打开书架 / 阅读器」：书架显示书名与百分比；点左右翻页、右上「刷新」刷新书架
   （离线时兼重连）、长按退出。
3. 点书打开：**直接进入上次读到的章节和页面**（按 `chapter_index + chapter_percent`
   还原），不再先停在目录；需要换章时点屏幕中央区域打开阅读菜单，点「目录」。目录页：点章节进入；
   左右滑翻页；点顶部或长按回书架。
4. 阅读页：页眉右侧显示 `页码/总页数 · 全书 N% · 本章 M%`（放不下自动缩短）；
   点右/左或左右滑翻页；到章末自动进下一章，到章首自动退上一章；上下滑不再改字号；
   长按页面不再返回；点屏幕中央区域打开菜单，菜单「关闭」直接回书架（无顶部返回图标）；
   点页眉整条打开快速设置。

| 检查项 | 期望 | 不符合时 |
| --- | --- | --- |
| 登录 | 首次启动显示登录页，登录成功后 5 秒内显示书架；已保存账号则直接自动登录；Wi-Fi 未就绪时每 10 秒自动重试 | 登录页看「登录失败：…」，自检看 `api: login failed` 的原因 |
| 登录报 HTTP 400 | 登录页显示「登录失败：…」（服务端提示用户名/密码为空）；USB 编辑配置后自检也会提示检查 `config.ini` | 服务端只在这两个字段为空时回 400：`[server]` 下的 `username` / `password` 没填全（键名必须是这两个），自检会打印 `pass=N bytes` |
| 登录回 200 但「没有 token」 | 日志里 `net: 200 N B POST /api/auth/login` 与 `api: login 200 NB, starts with:` | 看 `starts with` 后面：网页内容多半是热点/代理拦截，`{"error":...}` 则是服务端拒绝 |
| 书架 | 书名按行截断加 `…`，右侧有百分比 | 若全 0%，服务端可能没返回 `progress_percent` |
| 打开书 | 点书后直接出现在上次进度页，不是目录 | 看 `app.log` 的 `progress ...` 与 `reader: chapter ...` 起始页；旧缓存可用 KUAL「清空缓存」 |
| 目录 | 阅读菜单点「目录」进入目录页，首次约几秒（服务端现算目录，最多等 120 秒） | 超时看 `api: toc failed`；日志应有 `reader: menu -> toc` |
| 章末 | 翻到最后一页自动加载下一章，整屏刷新 | 只有最后一章会停在最后一页 |
| 进度 | 翻页后日志出现 `progress saved ...`；被限流会显示 `progress deferred ...` 并在窗口后自动重试；退出时强制保存，重进回到原页 | 手机端下拉刷新或重进同一本书应看到同一进度与百分比；若仍停在旧位置，把 `app.log` 的 `progress` 行发我 |
| 手机改进度 | 手机端读到新位置并保存后，Kindle 从书架重新打开同书，应落在新位置附近 | 若 Kindle 里有离线未同步的书，先在书架点右上「刷新」重新联网同步 |
| 返回书架 | 阅读菜单点「关闭」直接回书架（日志 `reader: menu close -> shelf`）；目录页点顶部或长按也回书架 | 每级都会先清屏再画下一级 |

进度按 App 的公式计算：`chapter_percent = round(页 / (本章页数 - 1) * 1000) / 10`
（**0..100 的百分数，一位小数**，例如 `77.3`），`chapter_percent = 100.0` 表示单页/章末；
`progress_percent = (chapter_index + chapter_percent / 100) / 章节数 * 100`，
以 `POST /api/books/{id}/progress` 写回，字段与 App 相同（`anchor_text: null`，退出/切章带
`"force": true`）。服务端对普通保存有 30 秒限流，限流时仍回 HTTP 200 但 body 是
`{"saved":false,"reason":"throttled","next_save_in":N}`，客户端会检查 `saved` 并稍后重试。

### 3.4 P1.2：离线缓存与离线阅读（已实现，真机验收暂缓）

> v0.8.1 的全部 P2 功能（书库、书架管理、封面墙、屏内键盘、划线与笔记、新排版设置与字体选择）
> 以及 v0.8.2/v0.8.3 的快速设置、登录页与切换账号、v0.9.0 的休眠与唤醒均可在本轮验收；
> 离线缓存（含新增的笔记缓存）待之后能稳定切换网络时再按本节复测
> （v0.8.2 起快速设置里已可开关飞行模式与 Wi-Fi）。

联网成功加载过的书架、目录、章节 HTML 和进度会自动缓存到
`/mnt/us/lightreader/cache/`（USB 上对应 `E:\lightreader\cache\`），无需任何设置：

- 已读过的章节再次打开直接读缓存，不联网、翻页更快；
- 断网或服务器不可达时启动，书架显示「书架（离线）」，阅读页页眉章节名后带「（离线）」；
- 离线翻章只会进入已经缓存过的章节，未缓存的章节提示「离线，本章尚未缓存」并停在原页；
- 离线时进度先保存在本地并标 `pending`，书架和下次进入仍回到上次位置；恢复网络后
  （书架右上「刷新」重连、下次在线启动或再次打开该书）自动强制回写服务端；
- 书架右上「刷新」按钮在离线时兼作重新联网，连上后恢复在线状态、刷新书架并补推离线进度；
- 需要清掉全部缓存时用 KUAL 菜单的「清空缓存」。

| 检查项 | 期望 | 不符合时 |
| --- | --- | --- |
| 在线缓存 | 连网读完一章后，USB 里能看到 `cache/books/<id>/ch0.html` 等文件 | 看 `app.log` 是否有 `could not cache chapter` |
| 断网启动 | 飞行模式下启动，几秒内显示离线书架，标题为「书架（离线）」 | 日志应有 `app: offline; shelf from cache (N books)` |
| 断网读书 | 点开读过的书，已缓存章节正常翻页；未缓存章节提示后回到当前页 | 未缓存时日志为 `offline，本章尚未缓存` 或对应错误 |
| 离线进度 | 退出重进回到离线时的页码；恢复网络后点书架右上「刷新」重新联网，手机端同步到最新进度 | 离线时日志为 `progress ... kept locally (offline)`，重连后应有 `pushed pending progress for ...` |
| 清空缓存 | KUAL「清空缓存」后 `cache/` 为空，下次启动必须联网重新拉取 | — |

### 3.5 P2 v0.5.0：阅读菜单、主题、排版设置与书签

KUAL →「打开书架 / 阅读器」进入一本书后测试：

| 操作 | 期望 | 不符合时 |
| --- | --- | --- |
| 点阅读页屏幕中央区域（横向中间 20% 且纵向中间 50%） | 打开 2×4 阅读菜单（v0.8.1 起无顶部返回图标）：目录 / 添加书签 / 书签列表 / 笔记列表 / 文本选择 / 排版设置 / 主题 / 关闭；点页眉整条打开快速设置，左右两侧仍翻页，中央列上半/下半（页眉与正文下方中间）不触发菜单 | 看 `app.log` 是否出现 `reader: menu` 相关行；点菜单外区域或长按可关闭 |
| 点菜单「关闭」 | 直接回到书架（不经过目录页），清屏后重绘书架 | 日志应为 `reader: menu close -> shelf` |
| 点「主题」 | 菜单保持打开并切换主题（简白→羊皮纸→夜间），纸色/墨色/分隔线同步变化，当前主题名显示在按钮上；`config.ini` 的 `theme` 写回规范 id | 检查 `config.ini` `[reader]` 中 `theme` 是否被改写，其余行/注释是否保留 |
| 点「排版设置」 | 进入 7 行设置页（独立 36px UI 字体）：顶栏返回箭头 + 标题，行：字体 / 字号 / 行距 / 左右边距 / 上下边距 / 对齐 / 主题，每行 `<`/`>` 或 `-`/`+` 即时重排并保持当前段落位置；「完成」、顶栏返回箭头或长按返回阅读页（v0.8.1 起底部提示行已取消） | 字号范围 24..72（±4），行距 1.20..2.40（±0.05），边距 8..200（±4）；字体/对齐/主题点中间值也能切换 |
| 字体选择 | 设置页「字体」行显示当前字体短名（如文泉驿微米黑）；点 `<`/`>` 或中间值在所有可渲染中文的已发现字体间循环（含 `/mnt/us/lightreader/fonts` 与系统字体，最多 32 个）；切换后正文与设置页立即换字体并重排 | 日志 `reader: N selectable font(s), current=...` 与 `reader: style ... face=...`；字体列表来自 `lightreader --fonts` 同一套扫描 |
| 设置写回 | `config.ini` 的 `font`、`font_size`、`line_height`、`margin_h`、`margin_v`、`align`、`theme` 七键更新，`[server]`、注释、其他键保留，无 `.tmp` 残留 | 重启阅读器后字体与设置应保持 |
| 菜单「添加书签」 | 提示「已添加书签」，`logs/app.log` 记录 `reader: bookmark <id> added ch=...`；手机端/服务端书签列表出现当前章与进度 | 看日志是否 `bookmark add failed: ...`；401 过期会自动重新登录重试一次 |
| 菜单「书签列表」 | 显示书签条数、章节名、百分比、文本预览；左右滑翻页；点书签跳到对应章节和位置 | 空列表应显示「还没有书签」和提示；离线/网络失败时回退本地缓存并提示 |
| 书签「管理」→ 点行内「删除」 | 删除成功并提示「书签已删除」，列表与缓存更新 | 离线时提示「离线，无法删除书签」（只读策略） |
| 离线书签 | 联网加载过的书签列表写入 `cache/books/<id>/bookmarks.json`；离线进入书签页只读显示缓存 | 离线时添加/删除应明确提示无法操作 |
| 长按 | 设置页/书签页长按返回阅读页；阅读页长按不触发返回也不进目录（v0.8.0 起）；目录页长按回书架 | 每级先清屏再画下一级 |
| 返回书架 | 阅读页切回书架后文字仍为正常黑色（不受深色主题白字影响） | 日志正常保存进度后退出 |

### 3.6 P2 v0.6.0：封面、章节插图、状态栏与文件夹

| 操作 | 期望 | 不符合时 |
| --- | --- | --- |
| 阅读页翻页（v0.6.1 修复，v0.8.0 沿用） | 点右/左或左右滑立即换页；页眉右侧页码与全书/本章比例、正文一起变；每 8 页整屏闪一下，其余翻页不整屏闪 | 若日志 `progress saved ... page=` 在增加但画面不动：确认启动日志是 `=== lightreader 0.9.0 ===`；仍有问题把日志和 `MXCFB_SEND_UPDATE` 行发我 |
| 书架封面 | 每本书左侧出现 3:4 缩略图；首次打开书架时先出列表，随后几秒内补齐图片（第二次局部刷新） | 日志 `app: cover <id> failed: ...` 说明下载失败；`app: cover <id> did not decode` 说明字节不是图片 |
| 封面缓存 | USB 里能看到 `cache/books/<id>/cover.img`；断网重启书架仍显示已缓存封面 | 没有文件说明 `could not cache cover`，检查卡是否写满 |
| 章节插图 | 章节里的 `<img>` 独占一页，按屏宽等比缩放、上下居中；前后文字各自从新页开始 | 日志 `reader: image ... failed` / `图片无法显示` 表示下载或解码失败；外链 `http(s)://` 会被跳过 |
| 插图缓存 | 看过一次的插图在 `cache/books/<id>/img_<8位hex>.bin`；离线重进该章仍能看到 | 未缓存时显示「图片未缓存」；日志 `not cached (offline)` |
| 状态栏 | 页眉左侧章节名、右侧「页码/总页数 · 全书 N% · 本章 M%」，太宽时依次缩短为「页码/总页数 · 全书 N%」「页码/总页数 · N%」；v0.8.1 起所有界面均无页脚，正文/列表延伸到下边距 | 百分比与手机端一致（允许 ±1%） |
| 文件夹筛选 | 服务端有书架文件夹时，点书架标题依次「全部 → 文件夹 1 → … → 全部」；书架、封面墙、管理、书库、目录页均无页脚（v0.8.1 起） | 服务端没有该接口时点标题静默保持「全部」，列表仍可正常翻页 |
| 主题一致性 | 在夜间/羊皮纸主题下，书架、目录、菜单、书签页都使用同一套纸色/墨色 | 若某页仍是白底，把该页截图和 `config.ini` 的 `theme` 发我 |

> 3.5 描述的是 v0.5.0 的 2×3 菜单；v0.7.0 起阅读菜单扩为 2×4，新增「笔记列表」「文本选择」两项，
> 书库搜索/文件夹管理等原计划顺延项在 v0.7.0 全部补齐，见 3.7；v0.8.0 排版设置重设计并支持字体选择、
> 页眉显示页码与阅读比例；v0.8.1（2026-12-18）起菜单去掉顶部返回图标、「关闭」直接回书架，
> 所有界面取消页脚，书架「刷新」与书库「排序」移到顶栏按钮，见 3.7 开头说明与各表。

### 3.7 P2 v0.7.0：屏内键盘、书库、书架管理、封面墙与划线笔记

> v0.7.1 修正了真机反馈的三处体验问题：书库页不再每 500ms 重复整屏刷新；文本选择操作栏改为
> 上排「高亮 / 下划线 / 波浪线」、下排「写笔记 / 取消」两行按钮，大字号下也能完整显示；
> 书架列表与封面墙的书名改用小一号字体并最多折成两行（末尾仍放不下才省略号）。
>
> v0.8.0（2026-12-17）新增：页眉右侧显示页码与全书/本章阅读比例；取消长按进目录与上下滑调字号；
> 排版设置改为固定 36px UI 字体的 7 行布局（顶部返回箭头 + 「完成」按钮），
> 新增字体选择并把所选字体路径写回 `config.ini` 的 `font` 键。
>
> v0.8.1（2026-12-18）：阅读菜单左上角的返回图标删除，菜单「关闭」改为直接回书架；
> 所有界面取消页脚（阅读页、书签、笔记、目录、排版设置提示、书架、封面墙、书架管理、
> 书架文件夹、书库、选择菜单），列表与正文向下延伸到下边距；书架顶栏改为
> `书库 / 管理 / 刷新`（刷新兼离线重连），书库顶栏改为 `个人 / 公共 / 排序 / 返回`
> （排序替代原页脚点击），选择菜单的页码移到标题栏右侧；书库/书架文件夹行尾的「选项」按钮
> 改为三点图标（v0.8.2，命中区域不变）。
>
> v0.8.2（2026-12-18）新增全局快速设置面板（顶部点按打开：飞行模式/Wi-Fi、亮度、同步、设置、
> 关于本机）；v0.8.3（2026-12-18）新增全屏登录页、保存账号自动登录与「切换账号」；
> v0.9.0（2026-12-19）新增自动休眠、手动休眠、磁吸保护套休眠与休眠唤醒；
> v0.10.0（2026-12-19）新增 PDF 阅读（内置轻量 PDF 引擎）与下载管理（Range 断点续传）；
> v0.11.0（2026-12-19）新增文字书离线缓存全本与手动删除，并将下载管理与离线缓存合并为
> 设置页唯一入口「离线缓存」（不再有单独的「下载管理」行）；详见下方「快速设置与系统设置」
> 「登录与切换账号」「休眠与唤醒」「PDF 与离线缓存」四张表。
> v0.11.1（2026-12-19）真机反馈修复：书架/书库等页面顶部标题栏点按与顶部下滑可打开快速设置；
> 修正快速设置/管理面板底部圆角与底边错位；PDF 与文字缓存进度页只显示总大小、按 5% 步进整屏
> 刷新，离线缓存管理页不再每 500ms 重绘；PDF 改为 `mmap` 按需读取，避免大体积扫描 PDF 打开时
> 内存不足退出。
> v0.11.2（2026-12-19）第二轮真机反馈：修复 `lr_canvas_fill_rect()` 负数 y 裁剪未缩减高度造成的
> 面板底边中间多出 40px 直条（这是圆角看起来不匹配的根因），面板顶部改为贴齐屏幕；PDF 解析名称/
> 字符串不再按文件剩余长度分配（115 MB 扫描件每遇短名称就分配 115 MB 导致 OOM），改为按 token
> 实际长度增长；离线缓存管理页返回/删除/缓存按钮精确垂直居中，按钮字体小一号；离线缓存状态行与
> 书架作者/进度行改用更小字号。
> 后续修正：Wi-Fi 管理页扫描失败也进入并显示提示（扫描改为轮询重试）；快速设置改为亮色
> 面板并加强卡片/页面边界；阅读页仅点屏幕中央区域唤醒阅读菜单，页眉整条用于打开快速设置，
> 收起后可再次打开。

先确认启动日志第一行是 `=== lightreader 0.11.2 ===`。

**屏内键盘**（由书库「搜索」、新建/重命名文件夹、写笔记/编辑笔记自动打开）：

| 操作 | 期望 | 不符合时 |
| --- | --- | --- |
| 键盘布局 | 顶部标题，下方文本框显示已输入内容（6 行可见，超出自动滚动），候选条 9 个/页（`<`/`>` 翻页），底部 4 行键盘 | 若界面错位，记录当前字号（`font_size`）和 `logs/app.log` |
| 拼音输入 | 依次点 `n` `i`，候选条出现「你 尼 呢 泥 拟 逆 腻 匿 溺 昵」；点候选或按空格选第一个，文本出现「你」，拼音清空 | 换 `de` 应出现「的 地 得 德 底 登」；无候选时检查输入是否为有效音节 |
| 英文/符号 | 点 `中/英` 切到英文键盘输入英文；点 `符号` 进入标点页，选完自动返回 | — |
| 退格/清空/取消/确定 | 退格有拼音时先删拼音、无拼音再删文本；清空清空文本；取消返回不保存；确定返回输入结果；长按任意处取消 | 写笔记/搜索点取消后不应写入服务端 |

**书库**（书架右上「书库」）：

| 操作 | 期望 | 不符合时 |
| --- | --- | --- |
| 进入书库 | 顶部为标题 + `个人 / 公共 / 排序 / 返回`；默认个人书库根目录，先显示文件夹再显示书籍 | 离线进书库提示「离线，书库不可用」 |
| 个人文件夹 | 点文件夹进入；工具栏出现 `搜索 / 新建 / 上级 / 刷新`；行尾三点 = 进入 / 重命名 / 删除 / 取消，删除需确认 | 日志 `app: library load failed: ...` 时可看具体错误 |
| 个人书籍 | 点书直接进入阅读；行尾三点 = 阅读 / 移动 / 加入或移出书架 / 删除 / 取消（移动弹出文件夹列表，可选根目录/各文件夹） | 加入/移出后回书架应看到变化（`shelf_dirty` 自动刷新） |
| 公共书库 | 顶部切「公共」：先列出公共库（如「图书馆」），点入库后列出子目录/书籍；书籍行尾三点 = 阅读 / 加入或移出书架 / 取消 | 空库或挂载缺失目录会显示为空列表 |
| 搜索 | 点工具栏「搜索」弹出键盘，确定后列表只显示匹配项；清空关键字需重进/再搜空 | 无结果时列表为空（v0.8.1 起无页脚计数） |
| 排序 | 点右上「排序」循环 5 种：按最近阅读 / 名称升序 / 名称降序 / 时间从新到旧 / 时间从旧到新（替代 v0.8.0 的页脚点击） | 排序结果来自服务端，数量不变只换顺序 |
| 公共库分页 | 在公共库列表滑到最后一页再左滑，自动追加下一页直到加载完 `total` | 日志 `app: library load failed` 说明请求失败 |

**书架管理与封面墙**（书架右上「管理」）：

| 操作 | 期望 | 不符合时 |
| --- | --- | --- |
| 书架刷新 | 右上 `刷新`（v0.8.1 新增，替代原页脚点击）重新拉取书架，保留当前文件夹筛选；离线时点它先快速重连一次，成功后补推 pending 进度 | 日志 `app: shelf reloaded (N books)` 或 `app: back online`；书架各页底部不再有页脚 |
| 勾选与全选 | 点书行切换勾选（实心方块），标题显示「已选 N」；右上 `全选` / `全不选` 同步 | — |
| 移动 | 勾选后点「移动」，选择书架文件夹或「根目录（不分类）」，提示「已移动」，返回书架按新文件夹筛选能看到 | 日志 `app: moved N book(s) to folder X` |
| 移出书架 | 勾选后点「移出」，选「确认移出书架」，提示「已移出书架」，书籍在个人书库中变为「加入书架」 | 日志 `app: removed N book(s) from shelf` |
| 书架文件夹 | 点「文件夹」进入管理页：`新建` 用键盘输入名称；点文件夹「重命名 / 删除 / 取消」，删除需确认 | 离线提示「离线，无法管理文件夹」 |
| 封面墙 | 点「封面墙」切换为 3 列大封面网格（每页先出占位再补图）；点「列表显示」切回带缩略图列表 | 封面缺失时显示空白框，不反复重试失败封面 |

**划线与笔记**（阅读页点屏幕中央区域打开 2×4 菜单）：

| 操作 | 期望 | 不符合时 |
| --- | --- | --- |
| 菜单 | 无顶部返回图标；8 个按钮两列四行：目录 / 添加书签 / 书签列表 / 笔记列表 / 文本选择 / 排版设置 / 主题 / 关闭；点「关闭」直接回书架；字号很大时按钮自动变矮不溢出 | 点菜单外区域或长按关闭；日志 `reader: menu close -> shelf` |
| 文本选择 | 点「文本选择」进入选择模式，底部操作栏显示提示；点一个字出现选框，再点另一个字把选区扩展到两字之间（向左向右都可，点选区内部重选单字） | 选区应只覆盖文字行；点操作栏/操作栏外无文字行时不变；长按退出选择模式 |
| 划线 | 选区后点「高亮 / 下划线 / 波浪线」：提示「已添加划线」，正文立即出现高亮底带、实线下划线或点状波浪线；手机端打开同章看到相同样式高亮 | 日志 `reader: note <id> added ch=... occ=... style=...`；失败提示「笔记保存失败：…」 |
| 写笔记 | 选区后点「写笔记」打开键盘，确定后提示「笔记已保存」（内容为空提示「已添加划线」），默认样式为高亮；手机端笔记里出现该内容 | 取消键盘不保存任何笔记 |
| 重复文本定位 | 同一章里同一句话出现多次时，分别划线不同位置，各自落在正确的那一处（`range_start` 按不重叠出现次数计算） | 日志出现 `note ... not found in chapter` 表示服务端文本与当前章节不一致 |
| 笔记列表 | 菜单「笔记列表」显示「笔记 N 条」、原文与笔记内容（无内容显示「（高亮）」等）；左右滑翻页；空列表显示「还没有笔记或划线」 | 离线或网络失败回退 `notes.json` 缓存并提示 |
| 笔记编辑页 | 在列表点一条笔记进入编辑页：`改样式` 循环 高亮→下划线→波浪线（提示「样式已改为：…」）；`编辑笔记` 打开键盘回填原内容，确定保存；`删除` 删除该条；`返回` 回列表 | 离线时编辑页操作提示「离线，笔记只读」；长按返回列表 |
| 管理删除 | 列表右上「管理」→ 点某行直接删除（提示「笔记已删除」）；「完成」退出管理 | 离线提示「离线，无法删除笔记」 |
| 阅读页显示 | 退出选择模式/重新打开章节后，已保存的划线仍按 `style` 画在对应文字上；夜间/羊皮纸主题下选区与高亮底色仍可辨认 | 若位置偏移，把当前字号与截图发我 |
| 缓存与容错 | 联网打开书后生成 `cache/books/<id>/notes.json`；之后网络失败进入笔记列表仍能读到缓存的笔记（只读） | token 过期（错误含「过期」）会自动重新登录并重试一次，日志可见两次请求 |

**快速设置与系统设置（v0.8.2）**：

| 操作 | 期望 | 不符合时 |
| --- | --- | --- |
| 顶部点按 | 在书架、书库、阅读页等应用界面点顶部 48px 区域（或从顶部下滑；阅读页另有页眉整条均可，登录页与弹出的屏内键盘除外），从顶部弹出亮色「快速设置」面板（浅灰面板 + 白色卡片 + 深色边框区分页面/卡片边界）并压暗底层页面；点「收起」、面板下方、顶部区域或长按关闭后面板消失，底层页面原样恢复，可再次从顶部/页眉打开 | 顶栏按钮（y≥52）点击不受影响 |
| 飞行模式 / Wi-Fi | 飞行模式卡片是唯一无线开关，点按切换；开启飞行模式后 Wi-Fi 卡片显示「飞行模式已开启」且不可进入。Wi-Fi 卡片显示「已连接 · SSID」/「未连接 · 点击选择网络」，点按总是进入网络列表（每次最多显示 5 个，按信号排序）：点开放网络直接连接，加密网络弹键盘输密码；「刷新列表」重扫；子页左上「返回」回快速设置；扫描失败时列表页空态与面板底部都提示「扫描 Wi-Fi 失败」并可再点「刷新列表」；面板底部显示连接中/成功/失败原因 | 真机依赖 `lipc-set-prop com.lab126.wifid enable` 与 `wpa_cli -i wlan0`（扫描会等待约 2 秒轮询结果，同时尝试 `lipc-set-prop com.lab126.wifid scan 1`）；扫描或连接失败会在面板底部显示原因 |
| 亮度 | 亮度卡片显示当前值/最大值（如 `12 / 24`）；点 `-`/`+` 每次 ±1，点按或左右滑滑条直接设值；写入 `lipc-set-prop com.lab126.powerd flIntensity`（上限取 `flMaxIntensity`），无 lipc 时回退 `/sys/class/backlight/max77696-bl/brightness` | 真机档位上限由 `flMaxIntensity` 决定，读不到时按 0..24 |
| 同步 | 在书架/阅读场景下点「同步」会重新登录并补推 pending 进度（`--local` 本地模式提示「同步不可用」）；飞行模式开启时提示「飞行模式已开启」 | 失败时面板底部显示 `同步失败：…` |
| 设置 | 点「设置」进入设置页：服务器设置、用户管理、自动休眠、离线缓存、关于本机。服务器设置点地址用屏内键盘修改 `[server] url`，校验格式（`https://` 被拒绝）并保存到 `config.ini`，随后自动重新登录、刷新书架；用户管理显示当前账号（用户名 + 服务器）和「切换账号」按钮；自动休眠点按循环切换并写回 `[device] auto_sleep`（见下方休眠表）；离线缓存显示全本缓存与 PDF 下载已占空间，点按进入合并后的离线缓存管理页（见下方离线缓存表） | 修改 `[server]` 只改 `url`/`username`/`password` 三键，保留其他注释与键；保存失败提示「配置保存失败」 |
| 关于本机 | 显示设备名称、型号、固件版本、脱敏序列号（前 4 + 后 4 位，中间 `****`）；存储用量进度条显示已用/总量/百分比、可用空间、轻阅读缓存（`cache/` 占用）与其他数据（已用 − 缓存） | 设备信息来自 `lipc-get-prop com.lab126.system`、`/proc/device-tree/model`、`/etc/version.txt`、`/proc/usid`；存储来自 `statvfs(/mnt/us)` |

**登录与切换账号（v0.8.3）**：

| 操作 | 期望 | 不符合时 |
| --- | --- | --- |
| 首次启动 | `config.ini` 有 `url` 但 `username`/`password` 为空（示例配置默认如此）或保存的 `url` 无效时，直接显示登录页（标题「登录」）：服务器地址 / 用户名 / 密码 三个输入框 + 登录按钮，密码显示为 `*`，不显示底部提示文字；`url` 也留空则回退本地 `sample.txt` | 服务器地址可只填 `host:port`，登录时自动补 `http://`；`https://` 仍不支持，会提示「当前版本不支持 https://」 |
| 登录成功 | 点输入框用屏内键盘编辑（取消保留原值）；点「登录」先校验三项非空并调用 `/api/auth/login`，成功后把 `[server]` 三键写回 `config.ini`，直接用返回 token 进入书架（不重复登录） | 失败在登录页显示「登录失败：…」或「服务器地址无效」；日志 `login: saved credentials for <user>` / `login: ok user=... server=...`；配置写入失败写 `login: could not save` |
| 再次启动 | `config.ini` 已有完整登录信息则跳过登录页，按保存的账号自动登录并显示书架（离线且有缓存时显示缓存书架） | 启动日志 `app: config incomplete; showing login screen` 只在缺登录信息时出现 |
| 切换账号 | 快速设置 → 设置 → 用户管理 →「切换账号」打开登录页（标题「切换账号」，预填服务器地址，用户名/密码留空；有「返回」按钮且长按可取消），登录成功后保存新账号并重新连接，回到用户管理显示新用户名与「已切换账号 · 用户名」 | 取消显示「已取消切换账号」且不改动原账号；登录失败留在登录页 |

**休眠与唤醒（v0.9.0）**：

| 操作 | 期望 | 不符合时 |
| --- | --- | --- |
| 手动休眠 / 唤醒（电源键） | 不使用屏幕按钮：任意界面按一下 Kindle 物理电源键即手动休眠（`src/power.c` 从 evdev 找到带 `KEY_POWER` 的非触摸节点并读取按下事件），立即整屏刷新为休眠页（上方「轻阅读」、大字「已休眠」、提示「按电源键或打开保护套唤醒」与当前时间）并请求挂起；再按一下电源键唤醒，恢复休眠前的画面并整屏刷新。快速设置面板没有休眠按钮，底部提示为「点面板外或顶部区域收起 · 电源键休眠/唤醒」；面板开着时自动休眠或合盖休眠，醒来后仍停在面板 | 日志 `hw: power key at /dev/input/eventX name="..."`、`power: init ... pkey=1`、`power: sleep (power key) auto=N`、`power: awake after ... ms`；若 `power: no KEY_POWER input device found` / `pkey=0`，说明内核未提供带 `KEY_POWER` 的 evdev（可把启动日志和 `/proc/bus/input/devices` 发我）；若日志出现 `power: sleep aborted (external suspend during prep)`，说明 `powerd` 已直接响应了这次电源键，程序不会再次休眠 |
| 自动休眠 | 默认 5 分钟无触摸自动进入休眠（同上休眠页）；任何点按 / 滑动 / 长按 / 按住都会重新计时；停留阅读页、书架、快速设置或登录页均有效 | 日志 `power: sleep (auto idle) auto=300`；快速设置 → 设置 →「自动休眠」可循环切换 `已关闭 / 1 分钟 / 5 分钟 / 10 分钟 / 30 分钟`（点按立即生效并写回 `config.ini [device] auto_sleep`，底部提示「自动休眠：…」）；也可直接改 `auto_sleep`（秒，`0` 关闭，上限 86400） |
| 磁吸保护套休眠 | 应用启动时（保护套必为打开）记录霍尔传感器 `hall_detect` 的读数作为开盖基线并启用传感器；之后合上保护套，读数稳定变化约 0.75 秒后自动进入休眠（同休眠页）；打开保护套唤醒并恢复原画面 | 日志 `power: init ... hall=1(enable=... open=...)`、`power: cover closed (hall=... open=...)`；若 `hall=0` 说明内核未暴露 `wario_hall0/hall_detect`（或读失败），磁吸功能自动禁用但不影响手动/自动休眠 |
| 唤醒恢复 | 电源键唤醒，或保护套打开唤醒（未真正挂起时点屏幕也可唤醒）；唤醒后整屏刷新恢复原画面，唤醒那一下电源键与触摸/开盖事件会被丢弃，不会误触页面按钮或立刻再次休眠；唤醒后空闲计时清零 | 日志 `power: awake after ... ms`；唤醒后画面若为旧书页而非休眠页，说明挂起期间内核正常冻结了进程（按唤醒间隔判定已睡醒）；若唤醒后又自动睡着，请检查日志中是否出现 `power: sleep (power key)` 紧跟 `awake` |
| 退出恢复 | 退出应用时恢复启动前的 `preventScreenSaver` 与 `hall_enable` 状态（与 `lightreader.sh` 的 cleanup 一致） | 日志 `power: ...` 与启动脚本 `PREV_SS` 恢复逻辑不冲突 |

**PDF 与离线缓存（v0.10.0，v0.11.0 合并管理）**：

| 操作 | 期望 | 不符合时 |
| --- | --- | --- |
| 打开 PDF（首次下载） | 书架/书库里点一本 `format=pdf` 的书：若 `cache/books/<id>/book.pdf` 不存在，先显示「正在下载 PDF」页（书名、进度条、总大小、按 5% 步进的百分比；每次步进整屏刷新，不显示已下载字节数），完成后自动进入 PDF 阅读。下载中断（退出/断网/取消）后保留 `book.pdf.part`，下次打开或到 离线缓存 点按会发 `Range: bytes=<已有字节>-` 从断点续传；服务器忽略 Range 返回 200 时自动从头重下。离线且未下载时提示「PDF 尚未下载」 | 日志 `app: pdf book <id> "..." not downloaded yet`、`dl: queued book ...`、`net: download <got>B/<total>B /api/books/<id>/pdf_stream`、`dl: book <id> complete <n> bytes`、`app: pdf downloaded book=<id>`；失败显示「PDF 下载失败」并写 `dl: book <id> failed ...`；401 会自动重新登录重试一次 |
| PDF 打开空白/退出 | PDF 通过只读 `mmap` 按需读取（不再整份读入堆），解析名称/字面字符串/十六进制字符串时按 token 实际长度增长（不再按文件剩余长度分配，修复 115 MB 扫描件打开 OOM 退出 `lightreader: out of memory allocating 1149...`）；若某页图片解码失败，日志会出现 `pdf: image stream decode failed` 或 `pdf: JPEG decode failed (...)` | 若部分页面空白先看上述解码失败日志；仍退出时请把 `/mnt/us/lightreader/logs/app.log` 和该 PDF 发我 |
| PDF 阅读 | 新页面按灯全刷显示灰度页：顶部标题栏（书名、`页码 / 总页数 · 缩放模式`）；点左侧 2/5 或右滑=上一页，点右侧 2/5 或左滑=下一页；点中央区域弹出「PDF 菜单」：`缩放：适合页面/适合宽度`、`裁边：已开启/已关闭`、`跳页`（屏内键盘输入页码）、`关闭`；点菜单外或长按关闭菜单。`适合宽度`且页面高于可视区时，上下滑拖动页面。点顶部 72px 标题栏打开快速设置 | 日志 `pdfview: open book=<id> path=...`、`pdf: opened N page(s), X bytes`、`pdfview: close book=... page=.../N`；若页面空白或字形缺失，确认 `cache/books/<id>/book.pdf` 已完整（大小与服务器一致）并把该 PDF 的样式/截图与日志发我；加密 PDF 会提示「PDF 已加密，暂不支持」 |
| PDF 缩放 / 裁边 | 适合页面=整页等比居中；适合宽度=按屏宽放大（可上下滑）；裁边=先检测页面非纸色内容包围盒（留 8 像素边）再放大到满屏，去掉扫描/排版白边。切换后整页立即重绘 | 若裁边后内容被切掉，关闭裁边即可；整页全白时裁边等同适合页面 |
| PDF 进度 | 翻页/退出时保存本地进度并同步到服务器：`chapter_index=0`，`chapter_percent`/`progress_percent` 为页百分比（一位小数），`chapter_title` 形如「第 3 / 20 页」；退出时强制推送；离线/限流写本地 pending，下次联网打开书时补推；再次打开同一本回到上次页码附近（按百分比四舍五入） | 日志 `pdfview: progress saved page=<p>/<n> (xx.x%)`、`pdfview: progress deferred ...`、`pdfview: progress save failed: ...`；手机端进度应与 PDF 页码比例一致 |
| 已下载 PDF 离线阅读 | 下载完成后断网启动，书架点同一本 PDF 直接打开 `cache/books/<id>/book.pdf`，不再请求网络，翻页/缩放正常 | 日志 `pdfview: open ... offline`（通过无网络连接直接打开）；若缓存被「清空缓存」删掉则需重新联网下载 |
| 离线缓存管理页（合并入口） | 页面只在点按/滑动或缓存状态变化后重绘（停留时不会定时闪烁刷新）；快速设置 → 设置 →「离线缓存」（副标题显示全本缓存与 PDF 下载已占空间）：顶部「返回」+ 标题 + 右侧「已缓存 N 本 · 共占 X MB」；列表包含书架书籍（按书架顺序）以及已缓存但不在书架上的书（按 id），每行显示书名、状态与大小：`未缓存 · 点按缓存` / `部分缓存 6/24 章 · 2.1 MB` / `已缓存全本 · 12.4 MB` / `PDF 未下载 · 点按下载` / `PDF 已暂停 42% · a / b` / `PDF 已下载 · 8.7 MB`；右侧按钮：未缓存显示「缓存」，有缓存显示「删除」→ 第一次点变「确认删除」→ 第二次点执行删除；左右滑翻页，长按或「返回」回到设置；无书时显示「暂无可缓存的书籍」 | 日志 `offline: ...`（书名/章节/图片失败/完成/中断）与 `dl: ...`；离线时点缓存提示「离线，无法缓存」，删除仍可用；删除后 `cache/books/<id>/offline.json`、章节 `ch*.html`、插图 `img_*.bin`、`toc.json`、`cover.img`、书签/笔记缓存及 `book.pdf`/`.part`/`pdf.json` 都移除，但 `progress.json` 保留（`lr_cache_book_has_content` 返回 0） |
| 文字书缓存全本 / 续传 | 在离线缓存管理页点一本未缓存/部分缓存的文字书（或在书库三点菜单点「缓存全本/继续缓存」）：显示「正在缓存全本」进度页（书名、百分比、进度条、`第 X / Y 章 · 图片 A · 失败 F`、当前子步骤），完成后返回并提示「缓存完成」；单张图片失败会标记「部分完成：N 张图片下载失败」，再次点按只补缺失图片；每章缓存为 `cache/books/<id>/ch<i>.html`、插图按与阅读页同一 FNV-1a 哈希保存为 `img_<hash>.bin`（外部 URL 跳过），同时 best-effort 缓存封面、书签、笔记，进度写入 `cache/books/<id>/offline.json`；中断后已落盘章节/图片保留，再点只补缺 | 日志 `offline: caching book ...`、`offline: book ... complete (...)` / `offline: book ... partial (...)`、`offline: chapter ... failed: ...`、`offline: image ... failed: ...`；断网/401 自动重新登录重试一次，失败显示「缓存失败」；`cache/books/<id>/offline.json` 中 `state=2` 为完整；离线时点缓存提示「离线，无法缓存」 |
| 书库三点菜单（缓存/删除） | 书库/公共书库行尾三点菜单新增：`缓存全本`（部分缓存或 PDF 未完成显示「继续缓存」，已完成显示「已缓存全本」，点按提示已缓存）、`删除缓存`（仅 `has_cache` 时显示，需在确认菜单选「确认删除缓存」）；原 阅读/移动/加入或移出书架/删除/取消 保留 | 删除后回到书库行仍显示未缓存（封面缓存不算离线内容）；PDF 已下载的书删除缓存也会移除 PDF 下载记录，之后打开需重新下载 |
| 离线全本验收 | 对一本 TXT/EPUB 书在管理页点「缓存」等到 100%；断网重启后打开该书，逐章翻页与插图都离线可读；删除缓存后章节/插图消失但阅读进度保留；对 PDF 书在管理页点按/继续可断点续传，完成后显示「PDF 已下载」；「清空缓存」仍清空整个 `cache/` | 日志 `offline:`；若插图在离线阅读时显示「图片未缓存」，检查对应 `img_<hash>.bin` 是否存在及 `offline.json` 的 `images_failed` |

---

## 4. 后续阶段怎么装

P1 之后，`bin/lightreader` 变成真正的阅读器，安装方式不变：**替换 `extensions/lightreader/`，保留 `/mnt/us/lightreader/`**（配置、缓存、进度都在数据目录里，不会被升级覆盖）。

开机直达（P4）会额外改启动脚本，届时单独提供 `enable-autostart.sh` / `disable-autostart.sh`，并且先备份原文件。

---

## 5. 常见问题

**Q：我要不要装 WSL / Docker？**
不需要。CI 负责编译；Windows 只用来编辑配置和拷文件。真要本地编译也可以，但那是可选项，不是前置条件。

**Q：能不能不越狱？**
不能。KPW3 只能运行亚马逊签名的程序；不越狱无法执行自编译二进制。

**Q：会不会把 Kindle 变砖？**
本方案只写 `/mnt/us`（用户分区），不碰系统分区、不改引导。最坏情况是删掉 `extensions/lightreader` 恢复原状。真正的风险在越狱步骤本身，不在这个程序。

**Q：现在还要用 USB 改配置文件登录吗？**
不用了。v0.8.3 起首次启动会在设备上显示登录页，用屏内键盘输入服务器地址、用户名、密码，
登录成功后自动写回 `config.ini` 并记住，之后启动直接自动登录；要换账号在
快速设置 → 设置 → 用户管理 →「切换账号」。仍可用 USB 直接编辑 `config.ini`，两种方式等价。

**Q：登录显示 `登录失败 (HTTP 400)`？**
服务端在 `username` 或 `password` 为空串时返回 400（正文是「请输入用户名和密码」），
先在登录页确认用户名和密码都不为空；若是用 USB 改的配置，再看 `/mnt/us/lightreader/config.ini`：
[server] 段的键必须叫 `username` 和 `password`，两行都要有值，值不要加引号。改完跑一次「接口自检」，
日志里会打印 `api: login user="..." pass=N bytes`，`pass=0 bytes` 就是没读到密码。

**Q：登录回 200 却显示「登录响应里没有 token」？**
说明请求本身没问题，是回来的那份东西不像登录响应。日志里有三行可以直接区分：

```
net: connected to 192.168.32.10:58082
net: 200 523B POST /api/auth/login
api: login 200 523B, starts with: ...
```

- 冒号后面是 `text/html` 之类的内容（`starts with` 像网页）→ 中间有热点/运营商劫持页或代理，
  换 Wi-Fi 或关掉 Kindle 的代理再试；
- `starts with: {"error":...}` → 服务端明确拒绝了，日志会写成 `server says:`，按它说的改；
- `net: connected to` 的地址不是你要的那台 → `config.ini` 的 `url` 被改过。

日志在 `/mnt/us/lightreader/logs/app.log`（USB 挂载后 `E:\lightreader\logs\app.log`）。
同一次运行单独存为 `last-run.log`，屏幕画的也是它。

同一份账号用手机 App 能登录、Kindle 不能时，先看这几行，不要反复改密码。
