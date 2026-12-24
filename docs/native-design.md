# 轻阅读 Kindle 原生版 · 技术设计

版本：v1.0.0（2026-12-23；首个正式版，含 v0.11.8 正文纯黑与副标题浅一档配色、v0.11.7 局部刷新优化、v0.11.6 当前章起离线缓存与唤醒同步）
路线：**从零写原生阅读器（C/C++）**
设备假设：**Kindle Paperwhite 3（KPW3，第 7 代，2015）**，固件 **5.16.2.1.1**
服务端：**不能改**，只适配现有 HTTP API

> “KW3”我按 KPW3 理解；如果你指的是 Kindle Keyboard 3（K3）或其他机型，结论会差很多，需先确认。

---

## 0. 实现状态与偏差（2026-12-23 更新）

P0 已在真机（KPW3 / 5.16.2.1.1）验证通过：framebuffer 为 `1072x1448, 8bpp, line_length=1088, mxc_epdc_fb`，
触摸为 `/dev/input/event1`（`cyttsp4_mt`，坐标范围与屏幕一致，无需变换）。

P1.1（v0.3.0，v0.4.1 修复，v0.8.1 调整导航，v0.8.2 快速设置，v0.8.3 登录页）：首次启动或未保存登录信息时
弹出全屏登录页（服务器地址 / 用户名 / 密码，屏内键盘输入）；登录成功后把 `[server]` 的
`url/username/password` 保存到 `config.ini`，再次启动直接自动登录、不再弹登录页。
书架选书后**直接进入上次读到的页面**（不再先停在目录），需要目录时点阅读页屏幕中央区域打开菜单后点「目录」。
触摸导航（v0.8.1 起，v0.8.3 后修正触发区）：阅读页只有点屏幕中央区域（横向中间 20% 且纵向中间 50%）
才打开菜单，菜单「关闭」直接回书架（不再有顶部返回图标）；左右两侧仍翻页；
点页眉（正文上方整条，含顶部 48px）打开快速设置。菜单「目录」进目录页，目录页点顶部/长按回书架；
长按阅读页与上下滑均不处理。阅读页右翻到章末自动进下一章、左翻到章首自动退上一章。进度进入时按
`chapter_index + chapter_percent` 还原。

v0.9.0（2026-12-19）补齐休眠与唤醒（`src/power.c`、`src/hw.c`）：默认 5 分钟无触摸自动休眠
（`[device] auto_sleep`，可在快速设置 → 设置 →「自动休眠」切换并写回），**按 Kindle 物理电源键
手动休眠、再按唤醒**（`power.c` 从 evdev 读取 `KEY_POWER` 按下事件，面板不设休眠按钮），磁吸保护套
合上（霍尔传感器相对启动基线变化并去抖）自动休眠；休眠时备份当前画布、画休眠页并整屏刷新，临时清
`preventScreenSaver` 后经 `powerd` 挂起；电源键 / 打开保护套 /（未真正挂起时）触摸唤醒后恢复原画布、
整屏刷新并丢弃唤醒那一下电源键/触摸事件。

v0.10.0（2026-12-19）实现 P3 的 PDF 与下载管理（`src/pdf.c`、`src/pdfview.c`、`src/download.c`、
`lr_http_download()`）：**不链接 MuPDF**，由内置轻量 PDF 引擎把 `/pdf_stream` 原文件解析并渲染成
8bpp 灰度页（经典 xref / xref 流 / 对象流、Flate/LZW/ASCIIHex/ASCII85/RunLength、页面旋转、矢量
路径、DCT/原始图片、内嵌 TrueType/CID 字体与兜底字体、Form XObject、ExtGState 透明度）；下载支持
`Range` 断点续传与 `.part`/`pdf.json` 记录，打开 `format=pdf` 的书自动下载并进入 PDF 阅读；快速设置
→ 设置新增「下载管理」（开始/续传、两次点按删除、显示已完成大小）。

v0.11.0（2026-12-19）实现手动离线缓存全本并合并下载管理（`src/offline.c`、`src/cache.c` 扩展、
`src/app.c`、`src/quickpanel.c`）：设置页只保留一行「离线缓存」（显示离线缓存与 PDF 下载已占空间），
统一管理页列出书架书与已缓存书；文字/EPUB/TXT 书点按/继续时逐章缓存 `ch<i>.html` 并按阅读页同一
FNV 哈希/路径规则下载缺失插图、best-effort 缓存封面/书签/笔记，状态写入 `offline.json`，中断后
只补缺失；PDF 书复用 Range 下载流程；有缓存行显示「删除 → 确认删除」，删除移除该书所有离线内容
（含 PDF/`.part`/`pdf.json`）但保留 `progress.json`；未缓存行显示「缓存」；书库三点菜单同步增加
「缓存当前章起/继续缓存/已缓存当前章起」与「删除缓存」（v0.11.6 起文字书范围改为当前章起到书末，
并新增唤醒后自动同步服务器进度，见下方 v0.11.6）；`reader.c` 的图片哈希/路径逻辑抽出为共享辅助函数。

v0.4.1 修正了两处进度同步问题：
- `chapter_percent` 与 App 一样是 **0..100 的百分数**（一位小数，
  `round(cur / (total - 1) * 1000) / 10`；服务端真实值如 `77.3`），不是 0..1 的小数。
  `progress_percent = (chapter_index + chapter_percent / 100) / chapter_count * 100`，也是 0..100。
- 服务端限流：30 秒内普通保存会返回 **HTTP 200** 但 body 为
  `{"saved":false,"reason":"throttled","next_save_in":N}`，实际不落库。客户端必须检查 `saved`，
  被限流/失败时把本地 `progress.json` 标成 `pending` 并按 `next_save_in` 重试；切章、退出
  （以及补推离线进度）发送 `"force":true` 绕过限流，`anchor_text` 显式传 `null`。

P1.2（v0.4.0，v0.4.1 补离线回写）补上离线缓存，待真机复验。实际缓存不用 SQLite 而是纯文本文件，
位于 `/mnt/us/lightreader/cache/`：

```
shelf.json
books/<id>/toc.json
books/<id>/progress.json
books/<id>/bookmarks.json      书签列表（空数组也是命中）
books/<id>/notes.json          整本笔记/划线（空数组也是命中）
books/<id>/ch<index>.html     服务端原文，逐字节保存
books/<id>/cover.img          封面原始压缩字节
books/<id>/img_<fnv32>.bin    章节插图原始压缩字节
books/<id>/offline.json       文字书离线缓存清单（v0.11.0；v0.11.6 起含 start_chapter）：当前章起范围、章节/图片计数、状态与错误
books/<id>/book.pdf           已完成的 PDF 原文件；.part 为断点，pdf.json 为下载记录（v0.10.0）
```

所有写入先写 `<文件>.tmp` 再 `rename` 覆盖，掉电不会留下半个 JSON；读取时文件缺失、
截断或 JSON 不合法都按未命中处理（`src/cache.c`，host 单测 `tests/cache_test.c`）。
行为约定：

- 联网拉到的章节/目录/进度/书架顺手落盘；已缓存的章节再次进入直接读盘，不发请求。
- 启动时先读完缓存再登录：有缓存只试一次登录，失败就进离线模式（书架标题/阅读页页眉
  标「离线」）；无缓存保持原来的 10 次重试。离线时点书架右上「刷新」即重新尝试联网。
- 进度总是先写本地 `progress.json` 再尝试回写服务端；离线或失败时本地仍是最新位置并带
  `pending=1`。重新联网（书架右上「刷新」重连、下次在线启动或再次打开该书）后自动用 `force:true`
  补推，成功才清掉 `pending`；存在 `pending` 本地进度时不会被服务端旧进度覆盖。
- 离线读到未缓存章节会显示「离线，本章尚未缓存」，不覆盖当前页（翻章失败同理，
  提示 1.5 秒后恢复原页）。
- 缓存目前不会因服务端 TOC `mtime` 变化自动失效，需要时用 KUAL「清空缓存」整目录删除。
  章节缓存没有容量上限，未做 LRU 淘汰。

v0.5.0（P2 首批：阅读菜单 / 主题 / 排版设置 / 书签；菜单与排版设置已被 v0.7.0/v0.8.x 扩展重设计）：
- 阅读页只有点屏幕中央区域（横向中间 20% 且纵向中间 50%，v0.7.0 起 2×4；v0.8.0 曾加顶部
  返回图标，v0.8.1 删除并改由「关闭」直接回书架；v0.8.3 后收窄原仅按 x 分三栏的命中范围，
  页眉整条改开快速设置），点菜单外区域或长按关闭；长按在菜单/设置/书签页一律返回阅读页。
- 主题表 `src/theme.c` 只保留 3 项：`light`（简白）、`sepia`（羊皮纸）、`dark`（夜间）。
  墨水屏的电量花在刷新上而不是底色上，浅色纸底在日光下不需要前光，因此不再保留十几种
  近似色；旧 App id 会映射到最接近的一套（`warm`/`apricot` → `sepia`，
  `night`/`slate`/`coffee` → `dark`，其余浅色与 `e_ink`/`paper` → `light`），未知值回退 `light`。
  每项映射 `paper/ink/panel/line` 四个 8bpp 灰度值，画布 `lr_canvas_set_ink()` 控制字形混合，
  `lr_canvas_clear()` 填纸色。
- 排版设置页（v0.8.0 重设计为 7 行、固定 36px UI 字体）：字体（循环切换）、字号 ±4、行距 ±0.05、
  左右边距 ±4、上下边距 ±4、对齐 left/justify、主题；
  修改即时重排并保留当前段落锚点，7 个键（含 `font`）写回 `config.ini [reader]`，保留注释与其他
  section/键，先写 `.tmp` 再覆盖；加载与保存都会规范化 `theme` 和 `align`。
- 书签接口：`GET/POST /api/books/{id}/bookmarks`、`DELETE /api/bookmarks/{id}`；添加时取当前页起始文本
  的 UTF-8 安全前 100 字符为 `text_preview`、前 30 字符为 `anchor_text`，`chapter_percent` 一位小数。
  列表缓存到 `cache/books/<id>/bookmarks.json`（空列表 `[]` 也算命中）；联网失败/离线回退缓存并提示，
  离线添加/删除明确拒绝。书签跳转按 `chapter_index + chapter_percent/100` 直达。
- 书架响应与缓存新增 `cover` 字段。

v0.6.0（P2 第二批：封面 / 章节插图 / 状态栏 / 文件夹筛选）：
- 图像层 `src/image.c` 用 vendored `stb_image.h`（v2.34）解码 JPEG/PNG/GIF/BMP，编译时关掉
  stdio/HDR/PSD/TGA/PNM/PIC，只留书里会出现的格式；解码结果统一成 8bpp 灰度（`r*299+g*587+b*114`），
  带 alpha 的格式额外保留一个 alpha 平面，无透明像素时丢掉 alpha。`16 MP` 以上的图直接拒绝，
  避免一张 40 MP 的图把 512 MB 内存吃光。
- 缩放是面积平均（box filter），只在原图比目标大时缩，不放大；绘制时按列宽等比缩放到目标矩形，
  透明像素与已经在画布上的纸色混合，所以 sepia/night 下的透明 PNG 不会出现白框。
- 章节模型：`src/html.c` 把 `<img>`/`<image>` 输出成独占一行的标记 `\x01src\x02`（`LR_IMG_MARK`/
  `LR_IMG_END`），`<img>` 优先 `src`、回退 `data-src`，`data:` URI 直接丢弃；`src/text.c` 让标记行
  不可断行，`paginate()` 让图片独占一页（前后强制分页），标记后的换行不产生空行。
- 图片地址对齐 App 的 `chapterImageUrl()`：`/` 开头直接用；相对路径去掉 `./` 后走
  `/api/books/{id}/image?path=<urlencode>`；`http(s)://` 外链跳过（客户端只连一个服务器）。
- 阅读页按需下载/解码，按标记在文本里的字节偏移缓存 `rimage`（改字号重排不会重复下载/解码）；
  原始压缩字节存 `cache/books/<id>/img_<fnv32>.bin`，离线时只能看已缓存的图，
  否则画「图片未缓存 / 图片无法显示」。
- 封面用书籍的 `cover` 字段（`/images/cover_144.jpg`），拼 `token=` 查询参数走
  `lr_api_fetch_binary()`（同一个函数也用于章节图片）；没有 `cover` 时不请求站内回退路径
  （该服务器对 `/api/books/{id}/cover` 返回 404）。封面字节存 `cache/books/<id>/cover.img`。
- 书架：每本书 96×120 起、随字号放大的 3:4 缩略图，内存里 16 个槽位轮换；先画列表再补封面
  （第二遍局部刷新），下载/解码失败的封面记住失败，不会每次重绘都重试。
- 书架分类：`GET /api/books/bookshelf/folders` 有数据时，点书架标题循环「全部 → 文件夹 1 → … → 全部」，
  按 `bookshelf_folder_id` 过滤；接口不存在或离线时静默退化为「全部」。书架/目录改用当前主题配色。
- 阅读页页脚改为「全书 N% · 本章 M%」，字号变大放不下时依次缩短右侧提示。

v0.6.1（翻页刷新修复）：
- 真机现象：阅读页点按/滑动翻页时日志 `progress saved ... page=` 在推进、触摸与进度
  都正常，但屏幕整页不动；菜单、主题、字号、章节切换等 `full=1` 的 GC16 操作正常。
- 根因：翻页走 `DU + UPDATE_MODE_FULL`。`DU` 只更新目标是纯黑/纯白的像素，而 v0.5.0
  的主题把纸色/墨色改成灰阶（如 light 249/31；v0.11.8 起正文墨色改为 0），翻页在面板上零像素变化；同时旧的
  `mxcfb_update_data` 把 `temp`/`flags`/`dither_mode` 放在了 PW3 的 hist 字段位置。
- 修复：`src/fb.c` 按 FBInk 的 PW3 布局重写 `mxcfb_update_data`（`hist_bw_waveform_mode`、
  `hist_gray_waveform_mode` 在 `temp`/`flags` 之前，`temp=TEMP_USE_AUTO`）；翻页改为
  `GC16_FAST + UPDATE_MODE_PARTIAL`（失败依次回退 `GC16 PARTIAL`、`GC16 FULL`），
  每 N 页清残影仍用 `GC16 + UPDATE_MODE_FULL`；等待完成用 8 字节
  `mxcfb_update_marker_data` + `_IOWR`。

v0.7.0（P2 收尾：屏内键盘 / 书库 / 书架管理 / 封面墙 / 划线与笔记）：
- 屏内键盘 `src/ime.c` + `src/ime.h`：`lr_ime_edit(scr, th, title, initial, out, cap, stopped)`，
  返回 1 确定 / 0 取消 / -1 停止。布局为标题 + 文本框（40px 字体、6 行可见、最长 240 行/2048 字节）
  + 候选条（9 个/页、最多 96 候选、`<`/`>` 翻页）+ 4 行键盘；支持中/英（`IMEK_MODE`）、符号页
  （`IMEK_SYM`）、空格（有拼音候选时选第一个）、退格（先删拼音再删文本）、清空、取消、确定、
  长按取消。候选为精确音节或前缀匹配，多音节输入只匹配前缀。键盘自带字体并在返回时关闭，
  不改 `scr->font`。
- 拼音表 `src/pinyin_data.c`（约 22.6 KB、401 音节、611 条候选）由 `tools/gen_pinyin.ps1`
  从 `freq6763.txt`（频率序 6763 字）+ `common3500.txt`（保留字符集 3500 字）+
  `pinyin.txt`（pinyin-data，多音字保留全部读音）生成；每音节去重按频率排序。
- API 扩展（`src/api.c`）：个人书库 `GET /api/books/personal?limit=&offset=&sort=&search=&root=1|folder_id=`；
  个人文件夹 `GET /api/books/folders?sort=`、`POST /api/books/folders`、`PUT .../{id}/rename`、
  `DELETE .../{id}`；`PUT /api/books/move` `{bookIds,folderId}`、`DELETE /api/books/batch` `{bookIds}`；
  书架文件夹 `GET/POST /api/books/bookshelf/folders`、`PUT .../{id}/rename`、`DELETE .../{id}`，
  批量 `PUT /api/books/bookshelf/batch`（加入）、`PUT /api/books/bookshelf/move`、
  `DELETE /api/books/bookshelf/batch`（移出）；公共书库 `GET /api/books/public/libraries?sort=`
  （`{folders:[{name,path,count,mount_missing}]}` 或含 `isLibrary` 的条目）与
  `GET /api/books/public?library=&path=&search=&sort=&limit=&offset=`（返回 `{folders,books,total}`）；
  笔记 `GET /api/notes/{bookId}`（蛇形字段）、`POST /api/notes`（驼峰字段
  `{bookId,chapterIndex,textContent,rangeStart,noteContent,style,color}`，回填 id/style/color 等）、
  `PUT /api/notes/{id}`（`{style?,noteContent?}`，只改传入字段）、`DELETE /api/notes/{id}`。
- 书架 `src/app.c`：头部右侧新增「书库」「管理」；`shelf_screen` 支持 3 列封面墙
  （`grid_geometry`/`paint_shelf_grid`/`warm_grid_covers`，管理页可切换回列表）。
  书架管理页（`manage_screen`）勾选多本后「移动」到书架文件夹/根目录、「移出」书架（二次确认）、
  「文件夹」进入书架文件夹管理（新建/重命名/删除）；操作后静默刷新并保留当前筛选，
  重置封面缓存（`reset_covers`）。所有写操作 401 含「过期」时自动重登重试一次。
- 书库页（`library_screen`）：「个人」按 `/api/books/folders` + `/api/books/personal` 浏览，
  「公共」按 `libraries` → 子目录/书籍浏览并在列表滑到底自动加载下一页；v0.8.1 起顶部「排序」按钮
  循环 5 种排序（`read_desc`/`name_asc`/`name_desc`/`time_desc`/`time_asc`，替代页脚点击）；「搜索」用屏内键盘；
  文件夹行尾三点 = 进入/重命名/删除（公共只有进入/取消）；书籍行尾三点 = 阅读 /（个人）移动 /
  加入或移出书架 /（个人）删除 / 取消；离线进书库直接提示不可用。
- 划线与笔记 `src/reader.c`：阅读菜单扩为 2×4（可用高度不足时自动压缩按钮高）：
  目录 / 添加书签 / 书签列表 / 笔记列表 / 文本选择 / 排版设置 / 主题 / 关闭。
  `RM_SELECT` 文本选择模式：从菜单或笔记列表进入（仅在线服务端书籍），点字按字符中心吸附，
  首次点选单字作为锚点、再点扩展，点选区内重选；底部两行操作栏（提示/选区预览 +
  高亮/下划线/波浪线/写笔记/取消），长按回到阅读页；写笔记默认 `style=highlight`，
  保存空内容提示「已添加划线」、非空提示「笔记已保存」。
- 快速设置浮层（`src/quickpanel.c` + `src/hw.c`，v0.8.2；v0.8.3 后改亮色并修正入口）：
  任意应用界面点顶部 48px（或从顶部下滑；阅读页点页眉整条）弹出亮色 Kindle 风格面板
  （浅灰面板、白色卡片、深色边框区分页面与卡片边界；v0.8.2 原为深色），关闭时恢复原画布
  （底层页面无需重绘），收起后可再次从顶部/页眉打开；飞行模式是唯一无线开关，Wi-Fi 卡片
  显示状态并总是进入网络列表（最多 5 个按信号排序；扫描失败也留在列表页显示失败提示，
  可点「刷新列表」重试；点网络连接，加密网络用 IME 输入密码）；`src/hw.c` 扫描会触发
  `wpa_cli`（并尝试 `lipc-set-prop com.lab126.wifid scan 1`）后轮询 `scan_results` 约 2 秒；
  亮度滑条/± 调节背光（`lipc-set-prop com.lab126.powerd flIntensity`，上限 `flMaxIntensity`，
  无 lipc 回退 sysfs）；
  「设置」进入服务器设置（编辑 `[server] url` 并重连，支持 `http://` 与 `https://`）、用户管理
  （显示当前账号，点「切换账号」弹出登录页，取消不改原账号，登录成功后保存新账号并重新登录）
  与「关于本机」（设备名称/型号/固件/脱敏序列号与存储用量）；「同步」重新登录并推送 pending 进度。
  笔记定位与 App 一致：`text_content` 为去空白选区文本，`range_start` 为章节去空白扁平文本中
  该文本之前不重叠出现的次数（`selection_occ`）；渲染时按相同算法（`flat_find_occ`）映射回
  当前章节原文字节范围。`paint_text_lines` 按与 `lr_draw_run` 相同的 justify 算法逐字计算 x 位置，
  先画高亮/选区底带再画文字，再画下划线或点状波浪线。
  `RM_NOTES` 笔记列表：模仿书签页（左右滑翻页、点行进编辑页、`管理` 后点行删除、头部「选文字」），
  显示原文与笔记内容（无笔记内容显示样式名）；`RM_NOTE_EDIT` 编辑页：改样式循环
  高亮→下划线→波浪线（PUT 只传 `style`，本地 `color` 保持不变）、编辑笔记（IME，
  PUT 只传 `noteContent`）、删除、返回。整本笔记列表首次打开章节时加载（`ensure_notes`）并缓存到
  `cache/books/<id>/notes.json`，离线或网络失败回退缓存并只读；所有笔记增删改在 401 含「过期」时
  重登重试一次。

v0.7.1（真机反馈修复）：
- 书库页 `library_screen`：循环不再无条件重绘；加 `dirty` 标记，只有翻页/切换/操作后才
  `paint_library + lr_screen_present(..., 1)`，等待触摸超时（500ms）不再整屏刷新。
- 文本选择操作栏 `select_bar_rects`：由单行 5 按钮改为两行（上排高亮 / 下划线 / 波浪线，
  下排写笔记 / 取消），按钮宽度按 3 列和 2 列分配，大字号下三字标签不再被省略号截断。
- 书架书名：新增书架专用小字号字体 `shelf_font`（`font_size * 3/4`，限制 20..48px），
  `shelf_line_h` 按该字体计算；书架列表与封面墙的标题通过 `shelf_line_end`/`shelf_title_lines`/
  `shelf_draw_title` 最多折成两行，最后一行仍放不下才省略；作者与进度行也使用该小字体，
  行高相应收紧以显示更多书。

v0.8.0（2026-12-17 阅读交互与排版设置重设计）：
- 页眉右侧改为页码 + 阅读比例，自适应选最长的可放下形式：
  `p/t · 全书 N% · 本章 M%` → `p/t · 全书 N%` → `p/t · N%`（上限页宽 66%）；页眉左侧仍是章节名
  （离线加「（离线）」）；页脚去掉比例，只留「点中菜单·点左/右翻页」。
- 阅读页不再响应长按返回/进目录（长按在覆盖层里仍关闭覆盖层）；删除上下滑动调字号，
  字号/字体等统一在排版设置里改。
- 阅读菜单顶部新增矢量返回箭头按钮（≥76px 命中区，不依赖字体箭头字符），点按直接回书架；
  「目录」按钮仍请求目录页。`lr_reader_run_book()` 返回 `0`（回书架/结束）、
  `LR_READER_TO_TOC=1`（菜单要目录）、`>1`（启动失败），`app.c` 的 `open_book_screen` 只在
  `LR_READER_TO_TOC` 时进入目录页，目录页返回（点顶部/长按）即回书架。
- 排版设置重设计（`settings_ui`/`settings_layout`/`paint_settings`/`settings_tap`）：
  固定 36px UI 字体（`ui_font`，随阅读字体路径变化重开，不改阅读字号）避免大字号挤压；
  顶栏返回箭头 + 标题，底部「完成」；7 行：字体 / 字号 / 行距 / 左右边距 / 上下边距 / 对齐 / 主题，
  每行 `<`/`>` 或 `-`/`+` 按钮 + 中间值框 + 分隔线；字体/对齐/主题点中间值也能切换；
  返回箭头、「完成」或长按回阅读页。
- 字体选择：`font.h/font.c` 新增 `lr_font_entry{path,name}` 与
  `lr_font_cjk_list(out,max)`，复用 `collect_fonts()`/`lr_font_open()`/`lr_font_can_render(中/文)`，
  只列出真的能栅格化中文的已发现字体并去重，常见字体内置短名（文泉驿微米黑等），最多 32 个；
  阅读器首次进设置页懒加载一次（`ensure_font_choices`，并保证当前 `scr->font_path` 在列表内）。
  `change_style()` 新增 `STYLE_FONT_FACE`：按当前阅读字号重开新字体、更新 `cfg->font` 与
  `scr->font_path`、重排并保存；`lr_config_save_reader()` 现写 7 个 `[reader]` 键（新增 `font`），
  `save_reader_keys` 原本已支持最多 16 键，`config_test` 同步覆盖替换旧 `font` 的用例。

v0.8.1（2026-12-18 菜单关闭与取消页脚）：
- 阅读菜单 `menu_layout()` 删除 `back` 矩形输出，只输出 `head` 标题区；`paint_menu()` 不再画左上角
  返回箭头，只画「阅读菜单」标题；`menu_tap()` 删除 back 命中分支，`case 7`「关闭」设
  `st->go_shelf=1` 并记录 `reader: menu close -> shelf`，由 `reader_main()` 的 `go_shelf` 分支
  `goto out` 直接回书架（`LR_READER_TO_TOC` 仍用于「目录」）。
- 所有界面取消页脚：`reader.c` 删除 `footer_base` 字段与 `paint_page`、`paint_bookmarks`、
  `paint_notes` 的页脚绘制；`compute_metrics()` 新增 `body_bottom = h - margin_v`，
  `body_h = body_bottom - body_top`，正文/书签/笔记行数 `bm_rows()` 都用到底部；设置页删除底部
  提示行（`hint_base`/`hint_ink`），只保留「完成」按钮。
- `app.c` 删除 `choice_menu`、`paint_shelf_grid`、`paint_shelf`、`paint_manage`、
  `shelf_folders_screen`、`paint_library`、`paint_toc` 的页脚绘制与相关 hint/计数文案；
  `list_geometry()`、`grid_geometry()`、`manage_geometry()`、`shelf_folders_screen`、`lib_geometry()`、
  `choice_menu` 的底部边界都改为 `fb.h - margin_v`（不再预留页脚行高），列表/网格/管理页可用行数相应增加；
  选择菜单页码 `p/t` 移到标题栏右侧。
- 被取消页脚承接的交互：书架顶栏 `shelf_buttons()` 由 2 个按钮改为 `书库 / 管理 / 刷新`，
  `shelf_screen` 点「刷新」返回 `-2`（与原页脚点击同一路径：重拉书架、离线时快速登录重连并补推
  pending 进度），删除 `ev.y >= g.ftop` 的底部点击；书库顶栏 `个人 / 公共 / 排序 / 返回`，
  `library_screen` 点「排序」循环 5 种排序并重载，删除页脚点击排序；离线书库提示改为
  「点书架刷新重新联网」；其余页脚只承载提示文案，无功能迁移。

v0.8.2（2026-12-18 全局快速设置与系统设置）：
- `src/quickpanel.c` / `src/quickpanel.h`：`lr_quickpanel_init(scr, cfg, config_path, hooks)`
  在 `lr_touch_init` 之后通过 `lr_touch_set_filter()` 安装全局手势过滤器（`qp_filter`）；
  顶部 48px（`QP_TOP_ZONE`）点按（或下滑）由过滤器消费并弹出浮层，浮层用
  `lr_touch_wait_raw()` 直接读取原始手势，期间底层循环暂停。打开前把整个画布备份到 `g.bg`，
  每次重绘把备份压暗（`C_DIM_DIV`）后绘制浮层；关闭时把 `g.bg` 拷回画布并整屏重绘，底层页面
  无需重画。主面板：飞行模式 / Wi-Fi / 设置 / 同步四张卡片 + 亮度滑条（`-`/`+` 每次 ±1，
  点按轨道或左右拖动直接设值）+ 底部提示行。
- `src/hw.c` / `src/hw.h`：硬件访问全部走外部命令或 sysfs，不链接库。飞行模式即无线总开关
  （`lipc-set-prop com.lab126.wifid enable 0|1`，读回 `lipc-get-prop`）；Wi-Fi 状态由
  `lipc-get-prop com.lab126.wifid ssid` / `currentEssid` 与 `wpa_cli -i wlan0 status` 判断；
  扫描 `wpa_cli -i wlan0 scan` 后读 `scan_results` 解析 SSID/信号/加密，字段对齐
  `bssid / frequency / signal level / flags / ssid`，最多 5 个；连接调用 `wpa_cli -i wlan0`
  （`add_network` / `set_network` ssid、psk、key_mgmt / `enable_network` / `select_network` /
  `save_config` / `reconfigure`），失败原因经底部提示行显示；背光优先
  `powerd flIntensity` 与上限 `flMaxIntensity`，失败回退
  `/sys/class/backlight/max77696-bl/brightness`；设备信息与存储用量读 `/proc`、`/sys`、`statvfs`。
- 亮度每次调整后写回硬件并刷新滑条；「同步」回调 `hooks.sync`（重新登录并补推 pending）；
  「设置」子页：服务器设置（编辑 `[server] url`，支持 `http://` 与 `https://`，保存后回调
  `hooks.apply_account` 重建连接并重新登录）、用户管理（当前账号 + 「切换账号」）、
  关于本机（设备名称/型号/固件/脱敏序列号 + 存储用量条与数值）。
- `src/ui.c` 新增 `lr_canvas_fill_circle()` 供滑条圆点、开关、图标使用。

v0.8.3（2026-12-18 全屏登录页与切换账号）：
- `src/login.c` / `src/login.h`：`lr_login_show(scr, cfg, config_path, heading,
  allow_cancel, token_out, token_cap, stopped)` 显示全屏登录页（独立 UI 字体），字段为
  「服务器地址 / 用户名 / 密码」（密码以 `*` 掩码），点字段弹出屏内键盘（完整拼音键盘）；
  按钮为「登录」，`allow_cancel` 时另有「返回」并允许长按取消。提交时校验非空、自动补
  `http://` 与 `https://`，调用 `POST /api/auth/login`；成功后写回 `cfg` 与
  `config.ini [server]` 的 `url/username/password`，把 token 复制给调用者并返回 1；
  取消返回 0，`stopped()` 触发返回 -1。
- `src/app.c` 启动：`server/user/pass` 任一为空时先显示登录页（标题「登录」，不可取消）；
  `lr_net_init` 失败（保存的地址非法）也回到登录页；登录成功后 `a.skip_login_once=1`，
  跳过启动时的重复登录。`src/main.c` 中 `[server] url` 留空且未进入应用时仍可回退到本地
  `sample.txt` 阅读路径（`lr_reader_run`）。
- `src/quickpanel.c` 用户管理页（`QP_USER`）：显示当前账号，点「切换账号」弹出标题为
  「切换账号」、允许取消的登录页；取消时提示「已取消切换账号」且不改原账号，成功后回调
  `hooks.apply_account` 重新登录，提示「已切换账号 · <user>」。
- 2026-12-19 修正：快速设置整体改亮色（`C_PANEL 232`、`C_CARD 252`、`C_EDGE 112`、
  `C_TXT 20`、`C_MUTED 84`、`C_TRACK_OFF 176` 等），卡片/页面用深色边框区分边界；
  Wi-Fi 卡片点按总是进入列表页，扫描失败时在页内显示「扫描失败，点刷新列表重试」并在底部
  提示，`lr_hw_wifi_scan()` 改为触发扫描后轮询约 8 次（约 2 秒），有表头且返回 0 才算成功；
  列表按信号强度降序排序后显示前 5 个。阅读页 `RM_PAGE` 点按改为只有落在屏幕中央区域
  （横向 `[w*2/5, w*3/5]` 且纵向 `[h/4, h*3/4]`）才进入 `RM_MENU`，左右仍翻页；落在页眉
  （`y < st.body_top`）时调用对外暴露的 `lr_quickpanel_open()` 直接打开快速设置，且浮层关闭后
  可反复从顶部/页眉再次打开。

v0.9.0（2026-12-19 休眠与唤醒）：
- `src/power.c` / `src/power.h`：全局电源管理（`lr_power_init` / `lr_power_shutdown` /
  `lr_power_activity` / `lr_power_idle_tick`）。`lr_power_init` 在
  `lr_app_run` / `lr_reader_run` 打开屏幕后调用，备份启动时的 `preventScreenSaver`、`hall_enable`
  与 `hall_detect`（保护套必为打开，记为开盖基线）；`lr_power_shutdown` 恢复原状态并释放画布备份。
- 空闲计时：`lr_touch_wait_raw` 把等待切成 ≤250ms 的 poll 分片，超时后驱动 `lr_power_idle_tick`；
  任何输入事件、按下/松开与按住（超时分支）调用 `lr_power_activity` 重置计时。无触摸的回退路径
  （`lr_screen_wait_touch` 与 `reader.c` 的 `sleep_ms`）同样按 250ms 分片调用 tick，因此长等待
  （30 秒提示、8 秒无触摸提示等）期间也能按时自动休眠。
- 磁吸保护套：每片 tick 采样 `hall_detect`，与启动基线不同且连续 3 次（约 0.75 秒）稳定即视为合盖；
  休眠期间合盖状态下令读数回到基线并稳定同样可唤醒，因此不依赖传感器高/低电平极性。
- 休眠流程：把整幅画布（W×H ≈ 1.55 MB）备份到独立缓冲，绘制休眠页（「轻阅读」/ 大字「已休眠」/
  「按电源键或打开保护套唤醒」/ 时间）并 `lr_screen_present(s, 1)` 全刷；若 `preventScreenSaver`
  原为 1 则临时清 0，请求 `powerd` 挂起（`lipc-set-prop com.lab126.powerd powerButton 1`，回退
  `lipc-set-prop -i` 与 `powerd_test -p`）。循环按三种信号判定唤醒：真实挂起造成墙钟跳变
  （`gettimeofday` 间隔 ≥2.5 秒）、`powerd state` 先离开 `active` 再回到 `active`、触摸手势
  （软休眠）或开盖回到基线。醒来后恢复 `preventScreenSaver`、画布并全刷、`lr_touch_drain()` 丢弃
  唤醒触摸，空闲计时清零并重读霍尔基线。`in_sleep` / `asleep` 防重入，休眠期间由同一进程同步阻塞。
- `src/hw.c` / `src/hw.h` 新增：`lr_hw_power_state`、`lr_hw_prevent_ss_get/set`、
  `lr_hw_power_suspend`、`lr_hw_hall_get_enable/set_enable/detect`、`lr_hw_powerkey_find`；霍尔
  路径优先 `/sys/devices/system/wario_hall/wario_hall0`（PW3）并提供回退；电源键发现扫描
  `/dev/input/event0..31`，用 `EVIOCGBIT` 找带 `EV_KEY`/`KEY_POWER` 且非触摸设备的节点。
- 电源键手动休眠/唤醒：`power.c` 以非阻塞方式打开该 evdev，在 `lr_power_idle_tick` 中读取；
  醒着时检测到 `KEY_POWER` 按下（`value == 1`）即调用休眠流程（原因记为 `power key`），休眠循环中
  再次检测到按下即软唤醒；进入休眠前与唤醒恢复后都排空电源键队列（`powerkey_drain`），避免触发
  休眠的那次按下或唤醒的那一下被重复处理。若 `powerd` 抢先在物理电源键上完成了挂起/唤醒（绘制
  休眠页耗时超过 4 秒即视为发生过外部挂起），则放弃再次挂起并恢复原画布（日志
  `sleep aborted (external suspend during prep)`）。外部挂起后 `idle_tick` 检测到墙钟跳变时也会
  排空电源键队列再重置计时，防止唤醒键立刻再次触发休眠。
- `src/quickpanel.c`：设置页增加第 3 行「自动休眠」（月亮图标，循环 `已关闭 / 1 分钟 / 5 分钟 /
  10 分钟 / 30 分钟`），点按即更新 `cfg->auto_sleep` 并调用 `lr_config_save_device()` 写回
  `[device] auto_sleep`（保留注释、`touch_device`、`flip_touch` 与其他段）；主面板不添加休眠按钮
  （`MAIN_PH 928`，底部提示电源键休眠/唤醒），设置页 `SETTINGS_PH 900`。
- `src/config.c` / `src/config.h`：`lr_config.auto_sleep` 默认 300 秒，加载时限制 0..86400；
  新增 `lr_config_save_device(path, cfg)`。`package/config.ini.example` 增加 `auto_sleep = 300`。
- `src/touch.c` / `src/touch.h` 新增 `lr_touch_drain()`；`src/app.c`、`src/reader.c` 接入初始化和
  退出清理；`src/lr.h` 版本升到 `0.9.0`。

v0.10.0（2026-12-19 PDF 与下载管理）：
- `src/pdf.c` / `src/pdf.h`：自研轻量 PDF 引擎（无第三方库）。解析经典 xref 表、PDF 1.5 xref 流、
  对象流 `/ObjStm`、`/Prev` 链与混合 `/XRefStm`；xref 损坏时扫描 `N G obj` 并用对象号枚举目录
  （`/Type /Catalog`）兜底。过滤器：FlateDecode（含 PNG predictor 10–15 与 TIFF predictor 2）、
  LZWDecode（EarlyChange）、ASCIIHexDecode、ASCII85Decode、RunLengthDecode、DCTDecode（保留 JPEG
  交给 stb_image）。页面树继承 `/Resources`、`/MediaBox`/`/CropBox`、`/Rotate`；`/Encrypt` 明确
  拒绝（「PDF 已加密，暂不支持」）。
- 渲染：所有绘制写入 8bpp 画布，颜色按主题映射在 `ink`（PDF 黑）与 `paper`（PDF 白）之间，支持
  深色主题反相；路径（`m/l/c/v/y/re/h` + `f/F/f*/S/s/B/B*/b/b*`）以 4×4 纵向子采样累积覆盖率的
  扫描线填充与粗线描边，`W/W*` 裁剪按路径包围盒近似；文字支持 `BT/ET/Tf/Tm/Td/TD/T*/TL/Tc/Tw/Tz/
  Ts/Tr/Tj/TJ/'/"`，内嵌 TrueType（`/FontFile2`，简单字体经 ToUnicode/WinAnsi/Differences 映射，
  Type0/CIDFontType2 用 CIDToGIDMap 或 Identity-H）由 stb_truetype 直接栅格化，Type1/CFF 或无内嵌
  字体经 ToUnicode/WinAnsi 映射后用阅读字体兜底；图片支持 DCT（stbi_load_from_memory 转灰度）、
  原始采样 1/2/4/8bpc 的 Gray/RGB/CMYK/Indexed（调色板串或流）、`/ImageMask`、`/SMask` 透明、
  `/Decode` 反相、内联图片 `BI…ID…EI`；Form XObject（`/Matrix`、`/BBox` 裁剪、独立 `/Resources`）
  与 `gs`（`/ca`、`/CA`、`/LW`）部分支持；忽略 Patterns/Shadings/Type3/JPX/CCITT 等少见特性。
- `src/net.c` 新增 `lr_http_download(net, path, resume_from, dest, &written, &total, cb, ctx, err)`：
  流式接收写入文件（不占内存）、`Range: bytes=N-`、206 追加 / 200 自动截断重下、解析
  `Content-Range` 得到总大小、增量解码 chunked、回调上报 `got/total` 并可返回非零取消（保留已写
  字节）。
- `src/download.c` / `src/download.h`：文件放在 `cache/books/<id>/book.pdf`（完成）、
  `book.pdf.part`（断点）、`pdf.json`（标题/作者/总大小/状态/错误）。`lr_dl_queue_add` 入队，
  `lr_dl_list` 扫描并刷新状态，`lr_dl_remove` 删三件套，`lr_dl_fetch_one` 逐本续传并在回调里
  `lr_power_activity` + `lr_power_idle_tick`（下载算活动但电源键/合盖仍可触发休眠），完成后原子
  重命名；`lr_dl_total_size()` 供设置页显示已完成总量。下载进度页由 `app.c` 绘制，401/过期时
  `connect_server` 重新登录后重试一次。
- `src/pdfview.c` / `src/pdfview.h`：PDF 阅读界面。左右 2/5 区域或左右滑翻页；中央区域打开
  「PDF 菜单」（适合页面 ↔ 适合宽度、裁边开关、跳页用屏内键盘输入、关闭）；顶部 72px 标题栏显示
  书名与 `页码 / 总页数 · 缩放模式` 并打开快速设置；适合宽度且页面高于可视区时上下滑调整
  `pan_px` 重绘；裁边先按适合页面渲染到临时缓冲求非纸色包围盒（±8px），再按该包围盒二次渲染到
  满屏；每页整屏刷新（GC16）。进度以 `chapter_index=0`、`chapter_percent`/`progress_percent`
  为页百分比（一位小数，`page/(n-1)*100`，`chapter_title` 为「第 X / N 页」），本地 `pending`
  先写再推服务端，节流/重试逻辑与文本阅读一致，退出强制推送；`scroll_top` 记录页码但不用于恢复
  （按百分比四舍五入还原页码）。
- `src/app.c`：`open_book_screen` 在目录加载后检查 `toc.format`（缓存 `toc.json` 也保存 format），
  为 `pdf` 时走 `open_pdf_book`：已有 `book.pdf` 直接打开；未下载且离线则提示；在线则入队并调用
  统一下载进度 UI，完成后 `lr_pdf_run`；返回书架后更新书目的进度百分比与章节标题。新增
  `app_downloads_screen()`（全屏列表：返回、每行标题/状态/大小、两段式删除、左右滑翻页、空态
  提示、点条目开始/续传）并通过 `lr_quick_hooks.open_downloads` 挂入快速设置 → 设置 →「下载管理」。
- `src/quickpanel.c`：设置页 5 行（服务器设置 / 用户管理 / 自动休眠 / 下载管理 / 关于本机），
  `rh = 136`、`SETTINGS_PH 900`，下载管理行显示已完成总大小；新增下载箭头图标与 `IC_DOWNLOAD`。
- 测试：`tests/pdf_test.c`（手写 PDF：形状、图片、Flate 内容流、旋转与渲染坐标、无 xref 扫描兜底、
  传入内置字体时验证文字渲染）；`tests/http_test.c` 增加 `/pdf`、`/pdfignore`、404 的流式下载、
  Range 续传与服务器忽略 Range 的回归用例。

v0.11.0（2026-12-19 离线缓存全本与删除，合并下载管理）：
- `src/cache.c` / `cache.h` 新增：共享图片缓存命名 `lr_image_src_hash()` / `lr_image_cache_name()`
  （FNV-1a 32 位，`img_%08lx.bin`）；`lr_cache_chapter_exists()` / `lr_cache_blob_exists()`；
  `lr_cache_book_has_content()`（忽略 `progress.json` 与自动缓存的 `cover.img`，避免仅加载封面
  的书被当成部分缓存）；`lr_cache_book_size()`；`lr_cache_book_remove_content()`（删除
  `cache/books/<id>/` 下除 `progress.json` 外全部文件/子目录，目录为空时 `rmdir`）；
  `lr_cache_total_size()`。
- `src/offline.c` / `offline.h`：
  - `lr_offline_item` 统一状态（`NONE / PARTIAL / COMPLETE / PDF_PARTIAL / PDF_DONE`，格式
    `UNKNOWN / TEXT / PDF`，章节/图片计数、PDF `got/total/pdf_state`、目录字节数、`has_cache`）。
    `lr_offline_get()` 优先读 `download.c` 的 PDF 记录/`book.pdf`，其次读 `offline.json`，否则由
    `toc.json` 与现有缓存判定（旧版边读边缓存的书显示部分缓存；仅封面缓存的不算离线内容）。
    `lr_offline_list()` 书架书按书架顺序 + 扫描 `cache/books/*` 追加已缓存但不在书架上的书（按 id 排序）。
  - 清单 `cache/books/<id>/offline.json`：`book_id/state/title/author/cover/format/chapters_total/
    chapters_done/images_done/images_failed/err`，`.tmp` 原子替换，每章结束更新。
  - `lr_offline_cache_book()`：读取或联网拉取并缓存 `toc.json`；`format=pdf` 直接返回
    `LR_OFFLINE_IS_PDF` 由 UI 转入 PDF 下载；文字书逐章处理：已缓存章节直接复用并从
    `lr_html_to_text()` 输出扫描 `\x01src\x02` 图片标记，`lr_image_server_path()`（绝对 `/...` 原样、
    相对路径去 `./` 后 URL 编码进 `/api/books/<id>/image?path=`，外部 http(s) 跳过）与
    `lr_image_cache_name()` 得到与阅读页一致的缓存名；已有 blob 跳过，缺少则
    `lr_api_fetch_binary()` + `lr_cache_blob_put()`；单张图片失败累计 `images_failed` 不中断，
    全部章节完成但存在失败时返回 `LR_OFFLINE_PARTIAL` 并保存错误摘要，下次点按补缺；章节拉取/写盘
    失败保存部分状态并返回 `LR_OFFLINE_ERR`（401 由 UI 重登后重试）；结束尽力缓存封面
    （`cover` 字段）、书签（`lr_cache_bookmarks_put`）与笔记（`lr_cache_notes_put`），失败不影响
    完整状态；回调 `lr_offline_progress`（章节/图片计数 + `stage`）可取消，`stopped` 也随时中断。
    `lr_image_server_path` 由 `offline.c` 提供，`reader.c` 的 `load_image` 改用共享哈希/路径。
- `src/app.c`：新增统一离线缓存管理页 `app_offline_screen()`（标题「离线缓存」，右侧
  `已缓存 N 本 · 共占 X`；每行书名 + `off_status_line()` 状态 + 按钮：`has_cache` 时
  `删除/确认删除`，否则 `缓存`；点条目或未缓存行的「缓存」进入 `app_cache_book_run()`，先尝试
  恢复离线连接，再按 `format`/PDF 记录/`lr_offline_cache_book` 的 `IS_PDF` 分流到 `download.c`
  的 Progress UI 或新的 `off_paint_progress()` 文字全本进度页（`正在缓存全本`、百分比、进度条、
  `第 X / Y 章 · 图片 A · 失败 F`、stage、底部休眠/续传提示）；成功/部分/中断/失败以底部 notice
  显示，致命错误弹「缓存失败」；下载与缓存回调均调用 `lr_power_activity()` + `lr_power_idle_tick()`；
  删除直接 `lr_cache_book_remove_content()` 并提示「已删除缓存」。原来的独立
  `app_downloads_screen()` / `dl_paint_manager()` / `open_downloads` 已删除；`app_download_one_ui()`
  保留作为 PDF 下载进度 UI。
- 书库/公共书库行尾菜单 `lib_row_book_actions()`：先 `lr_offline_get()`，新增「缓存全本 / 继续缓存 /
  已缓存全本」（act 6，已完整则提示已缓存）与「删除缓存」（act 7，仅 `has_cache` 时出现，经
  确认菜单「确认删除缓存」后删除）。
- `src/quickpanel.c` / `quickpanel.h`：设置页恢复 5 行（服务器设置 / 用户管理 / 自动休眠 / 离线缓存 /
  关于本机，`rh = 136`、`SETTINGS_PH = 900`）；第 4 行图标改为归档盒带勾 `IC_OFFLINE`，副标题
  「全本缓存与 PDF 下载 · 已占 X MB」；`lr_quick_hooks.open_downloads` 改名为 `open_offline`。
- 打开 PDF 的书（`open_pdf_book`）仍直接入 PDF 队列并显示下载进度；管理页/书库菜单走统一
  `app_cache_book_run`。
- 测试：新增 `tests/offline_test.c`（本机假服务端：2 章 + 2 图 + 外链跳过 + 封面/书签/笔记，
  验证 `LR_OFFLINE_OK`、文件与 `img_<hash>.bin` 命名、统一列表/状态、`offline.json`、PDF 格式识别
  `LR_OFFLINE_IS_PDF`、删除后 `progress.json` 保留且章节/图片消失）。

v0.11.1（2026-12-19 真机反馈修复）：
- 快速设置入口：`qp_filter()` 对 `SWIPE_DOWN` 改为按按压起点 `ev->y - ev->dy` 判断
  （起始点落在顶部 140px 内即打开，不再要求结束点仍在 48px 内）；`shelf_screen`、
  `library_screen`、`manage_tap` 与 `shelf_folders_screen` 的顶部标题栏/工具栏空白区域点按
  调用 `lr_quickpanel_open()`（书库顶栏按钮与书架文件夹切换保持原行为；仅无书架文件夹时
  点书架标题进入快速设置）。
- 圆角：`quickpanel.c` 的 `fill_rrect()` 以半开区间 `[x,x+w)` 计算四角，圆心由
  `x+w-1-r` / `y+h-1-r` 修正为 `x+w-r` / `y+h-r`，右侧与底边不再少 1 像素，底边中间与两侧圆角齐平。
- 进度刷新：`dl_paint_progress()` 只显示「总大小 X」与按 5% 取整的百分比/进度条；
  `dl_progress_cb()` / `off_progress_cb()` 仅在 5% 桶（或失败数/已知状态）变化时整屏刷新
  （`lr_screen_present(scr, 1)`），不再按秒/字节局部刷新。
- 离线缓存管理页：`app_offline_screen()` 在 500ms 无事件时只继续等待，不重绘不释放列表；
  页码、确认删除态、notice 或缓存完成后才回到外层重画。
- PDF 大文件：`lr_pdf_open_file()` 用 `open` + `fstat` + `mmap(PROT_READ, MAP_PRIVATE)` +
  `madvise(MADV_RANDOM)` 建立文件映射（`owns_data = 2`，`lr_pdf_close()` 用 `munmap`），
  只有读取到的对象页进入内存；`mmap` 失败时回退 `lr_read_file()`。`decode_image_obj()` 在
  图像流/JPEG 解码失败时写 `lr_log`。`tests/pdf_test.c` 增加临时文件 + `lr_pdf_open_file()`
  的渲染与缺失文件回归。

v0.11.2（2026-12-19 真机反馈第二轮）：
- PDF OOM 真正根因：`pdf.c` 的 `parse_name_bytes()` / `parse_literal_string()` /
  `parse_hex_string()` 用 `pp->n - pp->pos`（文件整体剩余长度）作为分配容量；对 115 MB
  扫描件，解析目录对象里的第一个短名称 `/Metadata` 就申请约 115 MB arena 块，第二个名称
  即 OOM 退出。现改为 `pstrbuf` 动态增长，结束时只复制实际 token 长度到 arena；`pdf_test`
  增加 8 MB 填充 + `lr_pdf_open_file()` 回归覆盖。
- 圆角：`lr_canvas_fill_rect()` 在 `y < 0` 时原来只把 y 置 0 而不缩减 h，导致 `panel_base()`
  的 `fill_rrect(0, -40, w, ph + 40, 28)` 的竖向矩形从 y=0 画到 ph+40，在圆角底边中间多出
  40px 直条。现在裁剪负 y 时同步 `h += y`，`panel_base()` 改为 `y = -28` 使顶部贴齐屏幕、
  底部保持 28px 圆角（并以 `ui.c` 修复保证不越界）。
- 字体与居中：`app` 新增 `small_font`（`font_size * 3 / 5`）与 `shelf_small_font`
  （`shelf_px * 2 / 3`），随 `refresh_shelf_font()` 一起重建；离线缓存管理页「返回」与
  「删除/缓存」按字体 ascent/descent 垂直居中，按钮改用 `shelf_font`（小一号），状态行、
  页脚和右上角统计改用 `small_font`；书架列表/封面墙作者与进度行改用 `shelf_small_font`，
  行高与网格高度按新字号重新计算（标题仍为 `shelf_font`）；`quickpanel.c` 返回按钮的箭头
  与文字按组合中心对称摆放。

v0.11.3（2026-12-19 真机反馈第三轮）：
- 快速设置按需刷新：`main_tap` / `wifi_tap` / `settings_tap` / `server_tap` / `user_tap` /
  `about_tap` / `qp_tap` / `qp_drag` 均返回是否产生可见变化；`qp_run()` 只在返回 1 时调用
  `qp_paint()`。空白区域或没有下级菜单的标签点按不再整屏刷新；点按前暂存 notice，无变化时还原；
  打开 IME/登录页/离线缓存管理页后即使取消也返回 1 以恢复面板画面；亮度到达上下限或拖动值未变
  同样不重绘。设置页底部提示更新为「自动休眠点按切换 · 其余条目进入下一页 · 返回键回快速设置」。
- 屏内键盘大小写：`ime.c` 新增 `IMEK_CASE` 与 `im->upper`，字母页第三行由 `英(15)+7字母+退格(15)`
  调整为 `英(10)+7字母+大写/小写(10)+退格(10)`；英文模式（`!pinyin` 且大写开启）字母键绘制为
  大写并通过 `IMEK_PINYIN` 追加对应大写字母，候选条提示「英文输入（大写）」；拼音模式仍输入小写
  拼音字母；切到符号页时大小写状态保留。

v0.11.4（2026-12-19 第四轮真机反馈）：
- 设置入口：`lr_quick_hooks` 新增 `exit_kindle`；`quickpanel.c` 设置页扩为 6 行
  （`SETTINGS_PH = 1050`、卡片高 `rh * 6`），第 6 行「返回 Kindle」/副标题
  「退出阅读器并恢复 Kindle 系统界面」，新增 `IC_KINDLE` 退出图标；点按调用钩子并关闭面板。
  `app.c` 的 `app_qp_exit_kindle()` 置 `g_quit` 并调用 `lr_reader_request_stop()`（`reader.c`
  新增函数置 `g_stop`），使书架/PDF/文字阅读各路径都能立即退出；`lr_reader_run()` 本地模式也
  注册 `exit_kindle`。主程序以 0 退出，`lightreader.sh` 重启 Kindle 框架且不显示日志屏。
- 取消长按返回：删除/忽略 `LR_GESTURE_LONG` 的所有返回/关闭/退出分支——`app.c`（等待重试、
  choice_menu、空书架、书架、管理、文件夹、书库、目录、离线缓存管理页）、`reader.c`（全部阅读
  覆盖层）、`pdfview.c`（PDF 菜单与阅读页）、`quickpanel.c`（面板）、`ime.c`（键盘）、
  `login.c`（登录/切换账号）。为原先只能长按返回的界面补屏幕按钮：阅读页书签页顶部
  `添加/管理/返回`，笔记列表页顶部 `选文字/管理/返回`（`bm_header_rects` / `notes_header_rects`
  及对应 tap 调整）；其余界面沿用既有「返回/关闭/取消/完成/收起」按钮或标题栏返回。

v0.11.5（2026-12-19 第五轮真机反馈）：
- 飞行模式点按范围：`main_tap` 由整张卡片改为仅命中右上角开关矩形
  `(m + tw - 40 - 84, y1 + 34, 84, 44)`，点图标/标题/状态/留白返回 0，不触发重绘。
- Wi-Fi 名称：`hw.c` 的 `lr_hw_wifi_current()` 原来用 `strstr(buf, "ssid=")` 在
  `wpa_cli status` 多行输出中匹配，会先命中 `bssid=cc:db:...` 行导致显示 MAC；现新增按行首
  匹配的 `wpa_status_value()`，仅在 `wpa_state=COMPLETED` 且行首 `ssid=` 非空时采用，
  否则回退 lipc `ssid` / `currentEssid`。

v0.11.6（2026-12-23 当前章起离线缓存与唤醒进度同步）：
- 离线范围（`src/offline.c` / `offline.h`）：`lr_offline_cache_book()` 每次运行都从本地
  `progress.json` 的 `chapter_index` 重新推导起点（负数或缺失按 0，越界钳制到最后一章），只
  循环缓存该章起到书末的章节与插图；`offline.json` 新增 `start_chapter`（旧清单缺省 0），
  `chapters_total/done` 与进度页文案均相对当前范围。已落盘的章节/插图继续跳过复用，所以翻回
  更早章节后再次点按只补前面缺失的章节与图片，不会重下已缓存内容。`lr_offline_get()` 在清单为
  `COMPLETE` 且 `start_chapter > 0` 时检查本地进度：进度章更早或本地进度缺失则降级为 `PARTIAL`，
  管理页/书库菜单变为可继续缓存（`已缓存第 N 章起 · 点按继续缓存前面` / `继续缓存`）；起点为
  第 1 章或 PDF 仍沿用「全本」措辞。PDF 书仍走整本 Range 断点续传。
- 唤醒计数（`src/power.c` / `power.h`）：新增 `lr_power_wake_count()`，在柔性休眠循环返回后、
  准备阶段被外部挂起打断后的恢复、以及 `lr_power_idle_tick()` 检测到整机冻结后恢复三处递增；
  阅读页据此区分真实唤醒与普通超时轮询。
- 阅读页唤醒同步（`src/reader.c`）：`rstate` 增加睡前服务器已知位置基线
  `saved_pos`/`saved_pos_valid`（打开书时 `open_book_screen()` 已同步；`pending` 本地进度不算
  基线，每次被接受的保存与远端应用都会更新）以及远端应用暂存 `remote_prog`/`remote_apply`。
  阅读循环在 `lr_touch_wait()` 前后比较唤醒计数，检测到真实唤醒且处于阅读页时运行一次
  `wake_sync_book()`（快速设置面板打开时先记下，关闭回到阅读页后再同步）：离线书、飞行模式、
  无目录时跳过；GET `/api/books/{id}/progress` 返回过期时重新登录重试一次；失败或服务器无进度行
  时保持当前页，仅在有未同步本地改动时强制补推。服务器行与本地缓存位置一致（自己的 pending
  已落库但响应丢失，或两端位置相同）时清除 pending 并采用服务器 `last_read`，当前页还有未缓存
  翻页则补推；服务器行仍等于睡前基线时保留本地未同步翻页并强制补推；否则若服务器行比本地
  pending 更新（或本地无有效时间戳）则采用服务器进度：经 `remote_apply` 让 `open_chapter()`
  跳到新章节/页，`apply_remote_progress()` 以 `pending=0` 写回 `progress.json`（不回发 POST，
  不改变服务器 `last_read`），整屏刷新并提示「已同步其他设备的阅读进度」；服务器行不比本地
  pending 新时仍补推本地，避免丢失自己的未同步翻页。
- `src/app.c` / `src/quickpanel.c` / `src/cache.h`：离线缓存状态行、进度页标题
  （`正在缓存当前章起` / 第 1 章起为 `正在缓存全本`）、空态提示、书库菜单动作标签与设置页副标题
  随范围更新；`lr_offline_item` 增加 `start_chapter`。
- 测试：`tests/offline_test.c` 增加当前章起缓存（本地进度章为 1 时只请求第 2 章与其插图，计数与
  起点相对该范围）、翻回更早章节后完整状态降级为部分、再从更早章节补缓存并复用已缓存章节/
  目录/封面等用例；原有无进度缓存、PDF 检测与删除保留 `progress.json` 用例保留。

v0.11.7（2026-12-23 局部刷新优化）：
- 刷新分层（`src/lr.h` / `src/util.c`）：新增 `lr_refresh_local_full(int *count, int every)`
  统一推进局部重绘计数，达到 `full_refresh_every`（默认 8；≤0 关闭周期清残影）时返回 1 并清零；
  `tests/refresh_test.c` 覆盖 7 次局部 + 第 8 次全刷、every=1、every≤0 与 NULL 指针。
  `lr_screen_present(scr, 0)` 走 GL16 `UPDATE_MODE_PARTIAL`（降级 GL16_FAST/GC16_FAST 仍为
  PARTIAL），`lr_screen_present(scr, 1)` 才走 GC16 `UPDATE_MODE_FULL`。
- 阅读器（`src/reader.c`）：`present()` 在全刷时清零 `local_paints`，新增 `repaint_local()` 作为
  局部重绘入口：提示过期、书签/笔记增删失败或成功（未离开当前覆盖层）、笔记样式切换提示、文本选择
  点按与提示、笔记/书签管理按钮切换、书签/笔记列表翻页均改为局部刷新并按周期整屏清残影；进入/关闭
  覆盖层、模式切换、章节切换、唤醒同步跳转、排版/主题/字体变化、新建笔记返回阅读页、书签跳转失败
  后返回列表、IME 返回仍保持 `repaint_view(st, 1)`；翻页继续沿用 `turns % full_refresh_every` 的
  独立节奏。
- 应用界面（`src/app.c`）：选择菜单翻页、书架和书库翻页、书架管理勾选/翻页、书架文件夹翻页、离线
  缓存管理翻页/确认删除/删除/提示改用 `lr_refresh_local_full()` 节流；首次进入、覆盖层（选择菜单/
  键盘/提示/快速设置/文件夹管理）返回、列表重载或切换模式/文库/排序、工具栏动作、封面墙切换与书籍
  打开保持整屏刷新。
- 快速设置（`src/quickpanel.c`）：记录 `painted_state`/`local_paints`，同状态同高度重绘（亮度拖动、
  Wi-Fi 扫描/连接后的列表与提示、面板内开关提示等）只对 `[0, ph)` 面板区域发 GL16 局部刷新，每
  `full_refresh_every` 次整屏清残影；打开面板、切换子页/面板高度变化、IME 返回或关闭恢复背景快照
  仍整屏刷新。

v0.11.8（2026-12-23 文字配色）：
- 主题正文改为纯墨色（`src/theme.c`）：`light`/`sepia` 的 `ink` 由 31/64 改为 0（纯黑），`dark` 的 `ink` 由 190 改为 255（纯白）；`lr_canvas_set_ink()` 与字体反锯齿混合后，全覆盖笔画为纯黑/纯白，边缘更深，解决正文发灰、发雾、不清晰。PDF 文字此前已按纯墨色渲染，保持不变。
- 副标题/次要文字统一 `lr_theme_subink()`：由原来的 70% 墨色（纸色主题约 96/115，偏浅灰）改为 93% 墨色，即比正文浅一档（纸色主题约 17/16，夜间约 238）；`muted` 仍专用于分隔线、边框和占位底色。列表作者/进度/文件夹说明（已有）、PDF 页眉右侧页码信息（已有）、离线缓存/PDF 下载进度页副标题、登录页副标题/字段标签/占位文字、阅读器图片加载/失败提示、书签/笔记预览与笔记编辑器「原文/笔记/无笔记内容」提示、快速设置与屏内键盘辅助文字均改用该档颜色；书签/笔记/笔记编辑器原先的 `lr_theme_shade(th, 68/60)` 一并替换为 `lr_theme_subink()`。快速设置与屏内键盘自带调色板同步把正文设为 0、辅助文字设为 17（原 20/96 与 20/84）。
- 测试：`tests/config_test.c` 断言纸色主题正文为 0、夜间为 255，且 `lr_theme_subink()` 严格位于正文墨色与纸色之间。

HTTP 是自写的 socket 客户端（`src/net.c`），只支持 `http://`：Kindle 固件里没有可链接的
TLS 库；现已内置 mbedTLS 客户端与 Mozilla 根证书支持 `https://`。

实际实现与下文设计有几处**有意偏差**，以本文档其余章节为准时要先替换成这些结论：

| 原设计 | 实际实现 | 原因 |
| --- | --- | --- |
| FBInk 负责刷新 | 直接 `/dev/fb0` + `MXCFB_SEND_UPDATE`（`src/fb.c`） | 少一个 GPLv3 依赖；PW3 的 ioctl 结构已确认可用 |
| FreeType 光栅化 | `stb_truetype.h` 单头文件（`src/font.c`） | 不需要交叉编译第三方库，CJK 在 28–34px 下质量够用 |
| libjpeg/libpng 解封面 | `stb_image.h` 单头文件（`src/image.c`） | 同样不引入 `.so`；只需 JPEG/PNG/GIF/BMP |
| MuPDF 渲染 PDF | 自写轻量 PDF 解析/渲染器（`src/pdf.c`，v0.10.0） | 不链接 AGPL 第三方库、不增加交叉编译依赖；覆盖常见文字/扫描 PDF，加密/JPX/CCITT 等明确报错 |
| 运行期依赖 `.so`（freetype/curl/sqlite） | **单文件静态依赖仅 libc + libm** | `readelf` 只需校验 soft-float，无 `LD_LIBRARY_PATH` 问题 |
| Gumbo 解析 HTML | 自写 HTML 子集解析（P1.1，`src/html.c`） | 服务端 HTML 由其自身生成，标签集可控 |
| SQLite 存进度 | 先 JSON/ini 落盘（`/mnt/us/lightreader/state.*`） | 单机单用户，不需要数据库 |
| 与系统 UI 共存 | 启动器 `initctl stop lab126_gui`，退出时 `start` | 框架会在脚本运行时继续画主页/商城，翻页会混图 |

字体策略（2026-12-14 修正）：**内置一份中文字体，同时把发现逻辑修对**。真机第一轮
满屏方框，原因不是“CFF 画不出来”（stb_truetype 1.13 起就能解 Type2/CFF 轮廓），
而是当时只扫 `.ttf/.ttc`、候选上限 48 个，`/usr/java/lib/fonts` 里按字母序排在
`Kindle_*` 之后的中文面根本没被看到，最后回退到了西文字体。现在包内带一份
文泉驿微米黑（`wqy-microhei.ttc`，5 MB，Apache-2.0，见 `package/fonts/`），并且：

- 扫描 `.ttf/.ttc/.otf/.otc`，候选上限 192，每个根目录向下 2 层（`.otf` 常在子目录）；
- 顺序：`/mnt/us/lightreader/fonts` → `/mnt/us/fonts` → `assets/fonts`（内置）→
  `/usr/java/lib/fonts` → `/usr/share/fonts`；
- 判定用 `lr_font_can_render`（真的栅格化一次 `中`/`文`），不只查 cmap；
- 若一个能画的都没有，阅读器显示 “No Chinese font” 提示，而不是满屏方框。

---

## 1. 结论与边界

### 1.1 能实现什么

在 KPW3 上做一个独立的原生阅读程序：

- 登录现有「轻阅读」账号，拉取书架/书库
- 按章节拉取服务端解析好的 HTML，在本地排版、分页、翻页
- PDF 通过 `/pdf_stream` 下载后本地渲染
- 阅读进度与现有 App 双向兼容（章节 + 章节百分比 + 全局百分比）
- 中文排版、字号/行距/边距、主题、目录、书签
- 电子墨水刷新控制、休眠/唤醒、低内存运行
- 通过 KUAL 启动；可选的“开机直达”作为后期功能

### 1.2 不能实现 / 不建议

| 目标 | 结论 | 原因 |
| --- | --- | --- |
| 直接装 APK | ❌ | KPW3 是 ARM Linux，不是 Android |
| 改服务端加 OPDS/kosync | ❌（本轮） | 你已确认服务端不能改 |
| 解析 EPUB 原文件 | ❌（不需要） | 服务端只给章节 HTML，没有原文件下载接口 |
| 真正替换 Kindle 固件 | ⚠️ 不建议 | 签名/驱动闭源；只能“接管日常界面” |
| 复刻 App 的 TTS/AI 聊天/管理后台 | ❌ | 无扬声器、输入困难、墨水屏不适合 |

### 1.3 最重要的架构判断

**不要做 EPUB 解析器。**

现有 API 的阅读链路是：

```
GET /api/books/{id}/toc?stream=true          → 章节列表（title/href/line）
GET /api/books/{id}/chapter/{i}?href=...     → 该章 HTML（或按行号的纯文本）
GET /api/books/{id}/image?path=...           → 章节内图片
GET /api/books/{id}/pdf_stream               → PDF 原始流（Range）
GET/PUT /api/books/{id}/progress             → 进度
```

也就是说，服务端已经完成 EPUB/TXT 的解析、分章、图片重写。Kindle 端只需要一个**HTML 子集排版引擎**，而不是 ZIP/OPF/NCX/CSS 全套 EPUB 引擎。这能把工作量从“写一个阅读器”降到“写一个章节渲染器”。

代价：

- 排版效果由我们控制，不保证与 App 完全一致（通常可以更好）。
- 章节 HTML 的结构需要真实样本验证；需要容错解析。
- 不能离线保存“原书”，只能缓存章节 HTML（可接受）。

---

## 2. 设备约束（KPW3）

| 项 | 值 | 影响 |
| --- | --- | --- |
| SoC | i.MX6 SoloLite，Cortex-A9 单核 ~1 GHz，NEON | 单线程为主；避免重 CPU 任务 |
| RAM | 512 MB（系统占用后约 200 MB 可用） | 图片/PDF 必须限制缓存 |
| 屏幕 | 6"，1072×1448，300 PPI，16 级灰度 | 8bpp framebuffer，灰度渲染 |
| Framebuffer | `mxc_epdc_fb`，8bpp，line length 1088，rotation 3 | 用 FBInk 或直接 ioctl |
| 刷新 | A2 快刷有残影；GC16/GL16 质量高但慢 | 翻页 A2，每 8 页全刷 |
| 系统 | Linux 3.0.35-lab126，armel（soft-float），glibc 较旧 | 交叉编译需匹配 ABI |
| 输入 | 电容触摸，无实体键盘 | 手势 + 配置文件中登录 |
| 网络 | Wi-Fi，HTTP/HTTPS | libcurl；注意 `lr.local` 解析 |
| 存储 | 用户分区约 3 GB | 缓存可控 |
| 固件 | 5.16.2.1.1（最终版，停更） | 越狱稳定；KOReader 用 `kindlepw2` 包 |

越狱：KPW3 + 5.16.2.1.1 可用 LanguageBreak / WinterBreak2 等；装 KUAL 后可运行自制程序。

> 关键：`kindlepw2` 对应 **armel/soft-float**。不要用 armhf 工具链，否则 `ELF interpreter` 或浮点 ABI 不匹配。

---

## 3. 总体架构

```
┌──────────────────────────── KPW3（Linux 3.0.35 / armel）────────────────────────────┐
│                                                                                     │
│  ┌────────────────────────────── app ──────────────────────────────────────────┐    │
│  │                                                                              │    │
│  │  UI Shell                 Document Engine                 Services           │    │
│  │  ┌──────────────┐        ┌──────────────────┐          ┌────────────────┐   │    │
│  │  │ Home/Shelf   │        │ HTML parser      │          │ API client     │   │    │
│  │  │ Library      │        │ (Gumbo)          │          │ (libcurl)      │   │    │
│  │  │ Detail       │        │ Block/Inline     │          │ JSON (cJSON)   │   │    │
│  │  │ Reader       │        │ layout + pages   │          │ SSE parser     │   │    │
│  │  │ TOC/Settings │        │ PDF (MuPDF)      │          │ cache/store    │   │    │
│  │  └──────┬───────┘        └────────┬─────────┘          └───────┬────────┘   │    │
│  │         │                         │                            │            │    │
│  │  ┌──────┴─────────────────────────┴────────────────────────────┴─────────┐  │    │
│  │  │ Platform: FBInk refresh / evdev touch / powerd / fonts / files        │  │    │
│  │  └───────────────────────────────────────────────────────────────────────┘  │    │
│  └──────────────────────────────────────────────────────────────────────────────┘    │
│                                                                                     │
└──────────────────────────────────────┬──────────────────────────────────────────────┘
                                       │ HTTP（现有 API，不改）
┌──────────────────────────────────────┴──────────────────────────────────────────────┐
│ 轻阅读服务端                                                                         │
│ /api/auth/login  /api/books  /api/books/:id/toc  /api/books/:id/chapter/:i           │
│ /api/books/:id/image  /api/books/:id/pdf_stream  /api/books/:id/progress             │
│ /api/books/:id/bookmarks  /api/notes/:id  /api/books/:id/cover                       │
└─────────────────────────────────────────────────────────────────────────────────────┘
```

分层原则：

1. **Platform** 只依赖 Linux/FBInk/evdev，可在桌面模拟。
2. **Document** 不依赖网络，输入是 HTML 字符串，输出是页面/行。
3. **Services** 不依赖 UI，负责 API/缓存/SQLite。
4. **UI** 只做状态机 + 绘制，不直接发 HTTP。

---

## 4. 模块设计

### 4.1 目录结构

```
kindle-native/
├── CMakeLists.txt
├── cmake/
│   ├── toolchain-kindle.cmake
│   └── deps.cmake
├── src/
│   ├── main.c
│   ├── app.c / app.h              -- 应用状态机
│   ├── platform/
│   │   ├── fb.c / fb.h            -- FBInk 初始化、刷新、脏区
│   │   ├── input.c / input.h      -- evdev 触摸、按键
│   │   ├── power.c / power.h      -- 休眠/唤醒（自动/手动/磁吸）、画布备份恢复、空闲计时
│   │   └── time.c
│   ├── gfx/
│   │   ├── canvas.c / canvas.h    -- 8bpp 画布、矩形、灰度
│   │   ├── font.c / font.h        -- FreeType、glyph cache
│   │   ├── text.c / text.h        -- UTF-8、断行、绘制
│   │   └── image.c / image.h      -- stb_image、缩放、抖动
│   ├── doc/
│   │   ├── html.c / html.h        -- Gumbo → block/inline
│   │   ├── layout.c / layout.h    -- 行盒、分页
│   │   ├── page.c / page.h        -- 页面缓存、进度映射
│   │   ├── pdf.c / pdf.h          -- 内置轻量 PDF 解析与灰度渲染（无第三方库）
│   │   ├── pdfview.c / .h         -- PDF 阅读界面（翻页/缩放/裁边/跳页/进度）
│   │   ├── download.c / .h        -- PDF Range 断点续传下载与队列
│   │   └── offline.c / .h         -- 文字书当前章起到书末缓存、统一离线状态、图片哈希/路径与删除
│   ├── net/
│   │   ├── http.c / http.h        -- libcurl 封装
│   │   ├── api.c / api.h          -- 轻阅读 API
│   │   ├── sse.c / sse.h          -- 目录流解析
│   │   └── json.c                 -- cJSON 辅助
│   ├── store/
│   │   ├── db.c / db.h            -- SQLite
│   │   ├── cache.c / cache.h      -- 章节/封面/图片
│   │   └── config.c / config.h    -- ini 配置
│   └── ui/
│       ├── ui.c / ui.h            -- 通用控件
│       ├── home.c
│       ├── library.c
│       ├── detail.c
│       ├── reader.c
│       ├── toc.c
│       ├── settings.c
│       └── dialog.c
├── third_party/                   -- 固定版本、可复现构建
│   ├── fbink/
│   ├── freetype/
│   ├── libcurl/
│   ├── openssl/ 或 mbedtls/
│   ├── sqlite/
│   ├── cjson/
│   ├── gumbo/
│   ├── mupdf/
│   └── stb/
├── assets/
│   ├── fonts/                     -- 思源宋体 / 霞鹜文楷（按授权）
│   └── icons/
├── tests/
│   ├── test_html.c
│   ├── test_layout.c
│   └── golden/
├── tools/
│   ├── host_sim.c                 -- 桌面模拟器：PPM 输出 + 脚本输入
│   └── fetch_sample.py            -- 抓取样本（可选）
└── package/
    ├── lightreader.sh
    ├── menu.json                  -- KUAL 入口
    └── install.sh
```

### 4.2 核心数据结构

```c
typedef struct {
    char *text;          // UTF-8，块内文本（已合并 inline）
    int   len;
    uint8_t style;       // BOLD | ITALIC | UNDERLINE | SUP | SUB
    int   font_size;     // 相对基准的 pt/px
    int   align;         // LEFT / JUSTIFY / CENTER / RIGHT
    float indent_em;
    float margin_top_em;
    float margin_bottom_em;
} Block;

typedef struct {
    int    block;        // 属于哪个 block
    int    start;        // 字节偏移
    int    end;
    int    width;        // 像素
    int    baseline;
    int    flags;        // 行首/行尾/图片/分页
} Line;

typedef struct {
    int chapter_index;
    int first_line;
    int line_count;
} Page;
```

排版流程：

```
HTML → Gumbo → 遍历 DOM → Block[]（段落/标题/图片/分隔线）
Block[] → 逐字/逐词断行 → Line[]
Line[] → 按可视高度切分 → Page[]
Page → 绘制当前页（只画可见行）
```

### 4.3 HTML 解析

使用 **Gumbo**（HTML5，容错好，C，Apache-2.0）。只处理：

| 元素 | 处理 |
| --- | --- |
| `p`, `div`, `section` | 段落块 |
| `h1`–`h6` | 标题块（字号 1.15–1.6 倍，粗体） |
| `br` | 强制换行 |
| `blockquote` | 左右缩进 |
| `ul/ol/li` | 项目符号 / 序号 |
| `hr` | 分隔线 |
| `img` | 图片块；解析 `src`，相对路径按 `/api/books/{id}/image` 处理 |
| `b/strong`, `i/em`, `u`, `sub/sup` | inline 样式 |
| `a` | 保留文字，忽略链接 |
| `ruby/rt` | 可选：注音 |
| `table` | MVP 降级为纯文本（P2 再支持） |
| `script/style/iframe` | 丢弃 |

样式来源：

1. 标签默认样式（内置表）。
2. `style="..."` 里的 `font-weight`、`font-style`、`text-decoration`、`text-align`、`text-indent`、`margin`。
3. 忽略 `class`/`id`/外部 CSS（服务端 `buildHtml` 已剥离 `<link>`）。

实体：`&nbsp;`、`&amp;`、`&#x...;` 解码；UTF-8 校验；非法字节替换为 `U+FFFD`。

### 4.4 断行与排版

中文断行规则（简化但足够）：

- 任意两个汉字之间可断。
- 行首禁止：`，。、；：？！）》」』】〕…—·,.;:?!)]}` 等。
- 行尾禁止：`（《「『【〔([{` 等。
- 数字/英文单词整体不断；超长单词强制断。
- 连续空格折叠；`&nbsp;` 不折叠。
- 段落首行缩进 2em；标题不缩进。
- 对齐：默认两端对齐；标点悬挂可选（P1）。
- 行高：`font_size * line_height`，默认 1.65。`font_size` 是**一个 em**（CSS 的
  `font-size` 语义），不是 ascender 到 descender 的距离：之前用
  `stbtt_ScaleForPixelHeight`，WQY 的 hhea 跨度是 2401/2048 em，32px 实际只画出
  27px 的字，这是前两轮“数字看着不小、真机却小”的原因。
- 上下边距：默认 52px；左右 56px。字号默认 40px（一行 24 个汉字）。字号、行距、边距、对齐、
  主题与字体统一在阅读菜单的「排版设置」里修改（v0.8.0 起取消上下滑调字号），新值写回
  `config.ini` 的 `[reader]`（7 个键，含 `font` 字体路径）。

英文字体度量用 FreeType 的 `advance`；中文按方形 advance。每个 glyph 缓存：

```c
typedef struct {
    uint32_t codepoint;
    int      font_id;
    int      bitmap_w, bitmap_h;
    int      bearing_x, bearing_y;
    int      advance;
    uint8_t *bitmap;   // 8bpp alpha
} Glyph;
```

缓存上限：2048–4096 个 glyph；LRU 淘汰。字体文件用 `mmap`，避免整份读入。

### 4.5 页面与进度

- 章节加载后一次性排版（章节通常 5–50 页，内存可接受）。
- `Page[]` 只存行号范围，不存位图。
- `chapter_percent = round(current_page / (total_pages - 1) * 1000) / 10`（0..100，一位小数；
  单页章节按 App 的 `p=1` 记为 100.0）。
- `progress_percent = (chapter_index + chapter_percent/100) / chapter_count * 100`（与 App 的 `updateGlobalPercent` 一致）。
- 恢复：`chapter_index` + `chapter_percent` → `fraction = chapter_percent / 100` →
  `page = round(fraction * (total_pages - 1))`。
- `scroll_top` 固定 0，`anchor_text` 传 `null`（App 也传 0）。
- 进度上报：翻页后 3 秒防抖发普通保存（受服务端 30 秒限流，需解析 `saved` 与
  `next_save_in`，按窗口重试）；切章与退出带 `"force":true` 立即保存；离线/失败标 `pending`，联网后补推。

### 4.6 渲染与电子墨水

- 画布：1072×1448，8bpp 灰度，约 1.5 MB。
- 绘制：白底 → 文本/图片 → 输出到 framebuffer。
- FBInk 初始化后，用 `fbink_print_raw_data()` 输出整屏或脏区；或用 `fbink_refresh()` 刷新。
- 刷新策略（2026-12-16 v0.6.1 真机修正）：

| 场景 | 波形 / 模式 | 说明 |
| --- | --- | --- |
| 翻页 | `GL16` + `UPDATE_MODE_PARTIAL` | 灰度局部刷新（降级 GL16_FAST/GC16_FAST），只更新变化像素、不整屏闪 |
| 每 N 页 | `GC16` + `UPDATE_MODE_FULL` | 整屏闪一下清残影（N 为 `full_refresh_every`，默认 8） |
| 局部界面更新（v0.11.7） | `GL16` + `UPDATE_MODE_PARTIAL` | 快速设置同面板、选单/列表翻页、管理勾选、提示与书签笔记操作；每 `full_refresh_every` 次局部后做一次整屏 `GC16` 清残影 |
| 首屏 / 章节切换 / 进入或关闭覆盖层 / 主题 / 排版 | `GC16` + `UPDATE_MODE_FULL` | 每次都重画整屏 |
| 图片 | `GC16` + `UPDATE_MODE_FULL` | 灰度层次 |

- **屏幕独占**：Kindle 框架（`lab126_gui`）在 KUAL 脚本运行时仍会往 `/dev/fb0` 里画
  主页/商城。真机上表现为「书页和商城画面混在一起」以及「翻页刷新不完全」——顶部
  那条状态栏不在我们的刷新区域里，框架画的像素也永远不会被局部刷新纠正。现在
  启动器在运行阅读器前 `initctl stop lab126_gui`（sysv 固件用
  `/etc/init.d/framework stop`），退出时再 `start`；停任务会向进程组发 SIGTERM，
  所以先 `trap '' TERM` 再停，避免把 KUAL 启动的脚本自己杀掉。
- 每次重绘仍把整块画布写回 framebuffer（1.5 MB memcpy），刷新区域取整屏；
  翻页只是允许驱动按 `PARTIAL` 只处理变化像素。框架已停，不会有别的进程改 fb。
- **为什么 v0.6.1 之前翻页“没反应”**：`DU` 波形只更新目标像素为纯黑或纯白的点，
  非黑即白之外的内容会被留在原样。v0.5.0 引入主题后纸色/墨色变成近黑/近白灰阶
  （如 light 的 249/31），翻页仍用 DU 时 ioctl 成功、页码和进度也在推进，但面板
  一个像素都不动；菜单/主题/调字号/每 8 页全刷都是 GC16，所以看起来只有翻页坏。
  修复：翻页改用支持灰度的 `GC16_FAST` + `PARTIAL`（被驱动拒绝时依次退回
  `GC16 PARTIAL`、`GC16 FULL`），`DU` 不再用于页面刷新。
- PW3 的 `MXCFB_SEND_UPDATE` 结构是 **72 字节、含 `hist_bw_waveform_mode` /
  `hist_gray_waveform_mode` 在 `temp` 之前**的 i.MX6 布局（Zelda/Rex 的
  `dither_mode`/`quant_bit` 字段不在这个位置）。两种布局刚好都是 72 字节，ioctl
  号相同，字段顺序错时驱动不会报错而是静默读到错的 `temp`/`flags`/hist 值。
  `src/fb.c` 已按正确布局定义；等待刷新完成用 8 字节
  `struct mxcfb_update_marker_data`（`_IOWR`），不再走“不支持则延时”的回退。
- 夜间模式：不建议硬件反色（KPW3 支持有限）；用深灰底 + 浅灰字，减少残影。
- 禁止：动画、渐变、阴影、圆角、实时模糊。

### 4.7 输入

- 扫描 `/dev/input/event*`，用 `EVIOCGBIT` 找带 `ABS_MT_POSITION_X` + `BTN_TOUCH` 的设备。
- 支持 multitouch protocol B；单点即可满足 MVP。
- 手势：
  - 左侧 25% 点按：上一页
  - 右侧 25% 点按：下一页
  - 中间 50% 点按：菜单
  - 左滑/右滑：翻页
  - 上滑/下滑：不处理（v0.8.0 起取消调字号）
  - 长按：覆盖层内关闭/返回；阅读页不处理（v0.8.0 起取消长按目录）；目录页长按回书架；书架长按退出
  - 阅读菜单「关闭」：直接回书架（v0.8.1 起删除顶部返回图标；「目录」进目录页）
  - 书架右上「刷新」：刷新书架，离线时兼重新联网；书库右上「排序」：循环排序（v0.8.1 起替代页脚点击）
  - 所有界面不显示页脚；从顶部下滑：目录（P1；届时只认屏幕最上方一条，避免和调字号冲突）
- 触摸坐标需要按 framebuffer rotation 变换；用 FBInk 的 state 或实测校准。
- 按键：`KEY_POWER` 用于熄屏/唤醒（由系统处理）；`KEY_HOME`（如有）返回首页。

### 4.8 网络与 API 适配

libcurl easy 接口 + cJSON。所有请求带：

```
Authorization: Bearer <token>
User-Agent: LightReader-Kindle/0.1
Accept: application/json
```

接口封装：

```c
int api_login(const char *server, const char *user, const char *pass, char **token);
int api_shelf(BookList *out);
int api_latest(BookList *out, int offset, int limit);
int api_detail(int book_id, Book *out);
int api_toc(int book_id, Toc *out);              // 解析 SSE
int api_chapter(int book_id, int idx, const char *href,
                int start, int end, char **html);
int api_progress_get(int book_id, Progress *out);
int api_progress_put(int book_id, const Progress *p);
int api_cover(int book_id, const char *dest);
int api_image(int book_id, const char *path, const char *dest);
int api_pdf(int book_id, const char *dest);      // Range 续传
```

注意：

- `getToc` 用 `?stream=true`，返回 `data: {...}\n\n` 事件流；需要逐块解析，`type=progress/complete/error`。
- 章节请求：
  - `format=epub` 且 `href` 非空：`?href=<urlencoded>`
  - 其他：`?start=<line>&end=<next_line>`；最后一章 `end=total_lines`。
- 图片 URL：优先用章节 HTML 里的 `src`；若为相对路径，拼 `/api/books/{id}/image?path=...&token=...`。
- 封面：`/api/books/{id}/cover?token=...`；缓存为 300×400 灰度。
- HTTPS：内置 Mozilla CA 校验，可用 `tls_ca` 提供私有 CA/自签证书，或 `insecure_tls = 1` 显式跳过校验。
- 超时：连接 10s，读 30s；失败重试 2 次。
- 401：清除 token，进入登录引导。

### 4.9 存储

> 实现现状（v0.6.0）：尚未引入 SQLite。实际落盘为 `cache/` 下的 JSON、原始 HTML 与图片字节
> （布局见第 0 节），`state.db` 尚未创建；下表与 SQLite 表结构保留为后续设计目标。
> 书签列表缓存位于 `cache/books/<id>/bookmarks.json`，封面与插图分别是
> `cache/books/<id>/cover.img` 和 `cache/books/<id>/img_<fnv32>.bin`。

根目录：`/mnt/us/lightreader/`

```
config.ini
state.db            SQLite：token、设置、进度队列、书签
cache/
  shelf.json
  books/<id>/toc.json
  books/<id>/progress.json
  books/<id>/bookmarks.json
  books/<id>/ch<idx>.html
  books/<id>/cover.img          原始 JPEG/PNG 字节
  books/<id>/img_<fnv32>.bin    章节插图的原始字节
fonts/
logs/
```

SQLite 表：

```sql
books(id INTEGER PRIMARY KEY, title, author, cover, format, mtime, last_read, progress);
toc(book_id, idx, title, href, line);
progress_queue(book_id, chapter_index, chapter_title, chapter_percent, progress_percent, scroll_top, updated_at);
bookmarks(id, book_id, chapter_index, chapter_title, chapter_percent, text_preview, created_at);
settings(key TEXT PRIMARY KEY, value TEXT);
```

缓存失效：TOC 的 `mtime` 变化时清空该书章节缓存。

### 4.10 配置与登录

v0.8.3 起不再依赖 USB 编辑配置：首次启动缺少 `[server]` 的 `url/user/password` 时直接显示
全屏登录页，用屏内键盘填入并登录，成功后写回 `config.ini [server]`，以后自动登录；也仍可
通过 USB 预先编辑 `config.ini`：

```ini
[server]
url = http://192.168.1.10:8000
username = yourname
password = yourpass
connect_timeout = 10
read_timeout = 30

[reader]
font = /mnt/us/lightreader/fonts/wqy-microhei.ttc
font_size = 40
line_height = 1.65
margin_h = 56
margin_v = 52
align = justify
theme = light

[device]
auto_sleep = 300
```

- 支持 `http://` 与 `https://`；`url` 留空时本地 CLI
  阅读路径可回退到 `sample.txt`。
- 启动流程（`src/app.c`）：读配置 → 字段缺失或地址非法则显示登录页并 `POST /api/auth/login`
  → 成功后 token 保存在内存 `lr_net` / `app` 中并继续自动登录 → 拉书架进页面；之后每次启动
  用保存的账号密码自动登录，失败按离线缓存回退（见第 4.9 节缓存约定）。
- 切换账号：快速设置 → 设置 → 用户管理 →「切换账号」弹出可取消的登录页，成功后保存新账号
  并重建连接、刷新书架；取消不改原账号。
- 服务器设置：快速设置 → 设置 → 服务器设置可改 `[server] url`，校验后保存并重新登录。
- 自动休眠：`[device] auto_sleep`（秒，默认 300，0 关闭，上限 86400）；快速设置 → 设置 →
  「自动休眠」循环切换常用值并调用 `lr_config_save_device()` 局部写回（只改 `[device]` 的
  `touch_device` / `flip_touch` / `auto_sleep`，保留注释与其他段）。
- 历史设计里提到的 token 落库（SQLite）与“请通过 USB 配置服务器”提示已被屏内键盘登录页替代。

### 4.11 PDF

v0.10.0 起按以下方式实现（原 MuPDF 方案未采用，原因见上文偏差表）：

- 下载：`GET /api/books/{id}/pdf_stream`，流式写入 `cache/books/<id>/book.pdf.part`（不断重试时发
  `Range: bytes=<已有字节>-`，206 追加，200 自动从头重写），完成后改名 `book.pdf`；`pdf.json`
  保存书名/作者/总大小/状态。v0.11.0 起 PDF 下载与文字书离线缓存合并在「离线缓存」管理页
  （`app_offline_screen()`），PDF 条目同样可开始/续传与「删除 → 确认删除」。
- 渲染：内置 `src/pdf.c`（`lr_pdf_open_file` → `lr_pdf_page_count` / `lr_pdf_page_info` →
  `lr_pdf_render_page`），按调用方给出的 `scale` 与 `(ox, oy)` 直接绘制到 8bpp 画布；文本/图片/
  矢量全部转为灰度并在主题 `ink`–`paper` 之间映射（深色主题自然反相）。v0.11.1 起
  `lr_pdf_open_file()` 使用只读 `mmap` + `MADV_RANDOM` 按需分页读取文件（`lr_pdf_open_mem()`
  仍复制一份内存数据供测试/内存调用），100 MB+ 扫描 PDF 不再需要整份堆缓冲；渲染过程中临时
  位图/字形按页 malloc/free，解码后的内容流缓存在文档 arena 直到关闭；无需 Lua/JS/注释等
  交互层，AcroForm 只渲染外观（不处理表单填写）。
- 缩放 / 裁边：适合页面（整页居中）、适合宽度（按屏宽放大，上下滑拖动）；裁边先渲染一次求内容
  包围盒再按包围盒二次渲染；PDF 菜单内切换，另支持跳页（屏内键盘输入页码或页码数字）。
- 进度：`chapter_index = 0`，`chapter_percent = progress_percent` 为页百分比（一位小数，
  `page/(n-1)*100`），`chapter_title`「第 X / N 页」；按 `chapter_percent` 四舍五入还原页码。
- 已知限制：加密 PDF、JPX/JPEG2000、CCITT/JBIG2 扫描图、Type3 字体、Pattern/Shading、竖排
  Type0（Identity-V）文字不渲染或明确报错；CUPS/PS 复杂的剪裁路径只按包围盒近似；可用 stb_image
  解码的 JPEG 扫描件与常见 Office/LaTeX 文本 PDF 为主要目标。若后续确需完整 PDF 能力，再单独
  评估引入 MuPDF（AGPLv3）的体积/许可/交叉编译成本。

### 4.12 电源与系统集成

- 启动脚本 `lightreader.sh` 先记录 `PREV_SS` 再执行
  `lipc-set-prop com.lab126.powerd preventScreenSaver 1` 防止阅读时弹出屏保，退出时 trap 恢复。
- 应用内 `src/power.c` 也记录启动时的 `preventScreenSaver` 值（通常为 1）：休眠前临时清 0，
  否则 `powerd` 会忽略挂起请求；唤醒与退出时恢复原值。退出后脚本再恢复 `PREV_SS`，两者兼容。
- 自动休眠（v0.9.0）：默认 5 分钟无触摸（`[device] auto_sleep`，0 关闭，可在快速设置 → 设置 →
  「自动休眠」切换）。空闲计时由触摸等待分片（≤250ms）驱动，任意触摸输入重置。
- 手动休眠 / 唤醒（v0.9.0）：直接使用 Kindle 物理电源键。醒着时按一下电源键进入休眠流程（绘制休眠页
  并挂起，日志 `power: sleep (power key)`），休眠中再按一下电源键唤醒；快速设置面板不设休眠按钮。
  程序通过 evdev 发现带 `KEY_POWER` 的非触摸节点（`lr_hw_powerkey_find`），非阻塞读取按下事件
  （`value == 1`），并在进入休眠前、唤醒后及外部挂起恢复后排空队列，避免唤醒键连触发。
- 磁吸保护套（v0.9.0）：启用 `/sys/devices/system/wario_hall/wario_hall0/hall_enable`，以启动时的
  `hall_detect` 为开盖基线；稳定偏离基线约 0.75 秒（3 次采样）视为合盖休眠，休眠中回到基线视为
  开盖唤醒。无传感器或读失败时自动禁用，不影响其他休眠方式。
- 挂起与唤醒：先备份画布、显示休眠页并整屏刷新，再清 `preventScreenSaver` 并调用
  `lipc-set-prop com.lab126.powerd powerButton 1`（回退 `powerd_test -p`）。唤醒判定综合墙钟跳变、
  `powerd state` 变化、触摸（未真正挂起时）与开盖；唤醒后恢复画布并整屏刷新，丢弃唤醒触摸。
- 唤醒进度同步（v0.11.6）：`lr_power_wake_count()` 统计真实唤醒；阅读页每次唤醒后 GET 服务器
  进度，其他设备推进了位置则跳到新章节/页并整屏刷新，否则保留并补推本地未同步翻页（详见第 0 节
  v0.11.6）。
- 电量：`lipc-get-prop com.lab126.powerd status` 或 `/sys/class/power_supply/...`（尚未接入 UI）。
- 时间：`time()` + 本地时区。
- Wi-Fi：由系统管理；同步前检查 `lipc-get-prop com.lab126.wifid enable`。
- 不要停止 `cvm`/`framework`：MVP 与原生系统共存，风险最低。
- “开机直达”：P4 可选，用 upstart 任务或替换启动脚本；必须提供恢复方法。

### 4.13 构建与工具链

目标 ABI：`arm-kindlepw2-linux-gnueabi`（armv7，soft-float / armel，与 KPW3 系统 glibc 匹配）。

已实现（仓库现状）：

- 工具链来自 `koreader/koxtoolchain` 的预编译包 `kindlepw2.tar.zst`（2026.08），不是 `kindlehf`——后者用于固件 ≥ 5.16.3。
- 开发机是 Windows，**不本地编译**；`.github/workflows/build.yml` 在 `ubuntu-24.04` 上跑：
  1. `host` job：用本机 gcc 编一遍（快速暴露语法错误），并跑 `lightreader --version`。
  2. `kindle` job：下载/缓存工具链 → CMake 交叉编译 → `file`/`readelf` 校验 → 打 KUAL 包 → 上传 artifact。
- 工具链定位容错：解包后 `find` 出 `*-gcc` 所在目录加入 `PATH`，避免压缩包层级变化导致 CI 失败。

`cmake/toolchain-kindlepw2.cmake` 关键内容：

```cmake
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR arm)
set(TOOLCHAIN_PREFIX "arm-kindlepw2-linux-gnueabi")
set(CMAKE_C_COMPILER "${TOOLCHAIN_PREFIX}-gcc")
set(CMAKE_C_FLAGS_INIT "-march=armv7-a -mtune=cortex-a9 -mfpu=neon -mfloat-abi=softfp")
```

编译选项：

```
-march=armv7-a -mtune=cortex-a9 -mfpu=neon -mfloat-abi=softfp
-O2 -ffunction-sections -fdata-sections -Wl,--gc-sections
```

依赖策略：

- 优先静态链接自有代码和小库（cJSON、gumbo、stb）。
- FreeType/libcurl/OpenSSL/SQLite 可动态链接，随包携带 `.so`，用 `LD_LIBRARY_PATH` 指定。
- 避免依赖 Kindle 系统里没有的新符号；用旧 glibc 工具链。
- 产物体积目标：< 20 MB（不含字体/PDF 库）。

宿主模拟器：

- 计划中：`-DLR_PLATFORM=host` 输出 PPM/PNG，读取脚本化输入；用于排版/UI 回归测试。
- 不依赖 FBInk/evdev；平台层用桩实现。
- P0 阶段先用 `host` job 做编译自检，模拟器在 P1 排版引擎落地时补上。

### 4.14 安装与启动（已实现）

代码与数据分离，升级只替换代码目录：

```
/mnt/us/extensions/lightreader/     ← 代码，随版本替换
├── config.xml                      KUAL 描述
├── menu.json                       菜单项
├── lightreader.sh                  启动器
├── probe.sh                        P0 探针 + 屏幕显示
├── showfile.sh                     用 eips 把文本画到屏上
├── bin/lightreader
├── lib/*.so                        （P1 起）
└── assets/fonts/                   （P1 起）

/mnt/us/lightreader/                ← 数据，升级不动
├── config.ini
├── state.db
├── cache/
├── logs/app.log  logs/probe.txt
└── tmp/
```

启动器要点：

- 用 `$(dirname "$0")` 定位自身，不依赖 KUAL 的 cwd。
- `LD_LIBRARY_PATH`、`HOME`、`TMPDIR`、`LR_DATA`、`LR_ROOT` 全部指向数据目录。
- 启动前 `lipc-set-prop com.lab126.powerd preventScreenSaver 1`，退出时恢复原值（`trap ... EXIT`）。
- FAT 分区不保留执行位，脚本会 `chmod 755` 一次兜底。
- 崩溃时用 `showfile.sh` 把日志尾部画到屏幕上——没有 SSH 也能看到原因。

KUAL `menu.json`：

```json
{
  "items": [
    { "name": "启动轻阅读", "priority": 1, "action": "sh ./lightreader.sh", "status": "enabled" },
    { "name": "设备探针（写入日志）", "priority": 2, "action": "sh ./probe.sh", "status": "enabled" },
    { "name": "清空缓存", "priority": 3, "action": "sh -c 'rm -rf /mnt/us/lightreader/cache/* /mnt/us/lightreader/state.db'", "status": "enabled" }
  ]
}
```

P0 探针输出（KPW3 预期值）：

```
lightreader 0.1.0
kernel: Linux 3.0.35-lab126 armv7l
fb: 1072x1448, 8bpp, line_length=1088, id=mxc_epdc_fb
fb: rotate=3, grayscale=16, smem_len=6782976
input: /dev/input/event1 name="..." abs=1 mt=1
input: /dev/input/event1 x=[0..1071] y=[0..1447]
result: ok
```

调试：

- 先跑「设备探针」，屏幕会直接显示结果；完整日志在 `logs/probe.txt`。
- 需要交互调试时再装 USBNetwork + SSH。
- `fbink -i` 可查看 framebuffer 信息（若已随 KOReader 装上）。
- 日志一律写文件：KUAL 启动的进程 stdout 会阻塞。

---

## 5. UI 设计（原生版）

### 5.1 首页

```
┌──────────────────────────────────┐
│ 轻阅读                  12:34 82%│
├──────────────────────────────────┤
│ 继续阅读                          │
│ ┌──────┐  书名                    │
│ │ 封面 │  第 12 章 · 36%          │
│ └──────┘  ▓▓▓▓▓▓░░░░░░            │
│                                  │
│ 书架                              │
│ ┌──────┐ ┌──────┐ ┌──────┐       │
│ │      │ │      │ │      │       │
│ └──────┘ └──────┘ └──────┘       │
│  书名     书名     书名           │
├──────────────────────────────────┤
│   书架        书库        我的    │
└──────────────────────────────────┘
```

### 5.2 阅读页

```
┌──────────────────────────────────┐
│ 第二章 雨夜    12/326 · 全书 12% │
│                                  │
│     正文第一段…………………………      │
│     …………………………………………          │
│                                  │
│     …………………………………………          │
│                                  │
│                                  │
└──────────────────────────────────┘
```

（v0.8.1 起无页脚；页眉右侧在放不下时自动缩短为 `页码/总页数 · 全书 N%` 或 `页码/总页数 · N%`。）

### 5.3 菜单

页面中央 2×4 面板：目录 / 添加书签 / 书签列表 / 笔记列表 / 文本选择 / 排版设置 / 主题 / 关闭
（v0.8.1 起无左上返回图标；「关闭」直接回书架，「目录」进目录页）。

### 5.4 视觉规范

- 只使用黑白灰；1px 边框；无圆角/阴影/动画。
- 正文默认：字号 32、行高 1.65、左右 56、上下 52、两端对齐（一行约 30 字）。
- 主题：墨白、米黄、羊皮纸、护眼绿、夜间（5 套足够）。
- 图标：24×24 线性，2px 描边。
- 点击区 ≥ 48px。

### 5.5 关键界面状态

- 首次启动：配置引导（显示 `config.ini` 路径与示例）。
- 登录失败：错误码 + “重试” + “查看日志”。
- 书架为空：一句话 + “刷新”。
- 章节加载：静态文字 + 细进度条（不用旋转动画）。
- 网络失败：已缓存章节可继续读；顶部提示“离线”。

---

## 6. 里程碑（按 1 人、业余时间估算）

### P0 · 骨架与可行性（1–2 周）

- CMake + 工具链 + 交叉编译 Hello World 上机
- FBInk 初始化、清屏、显示文字、局部刷新
- evdev 读取触摸，打印坐标
- 配置文件、日志、SQLite 打开

**验收**：KPW3 上运行，点击屏幕有坐标日志，屏幕能局部刷新。

### P1 · 阅读闭环（3–4 周）

- 登录、书架列表、详情
- TOC（SSE）、章节 HTML 拉取
- HTML → Block → Line → Page
- 中文断行、字号/行距/边距
- 翻页、进度恢复/保存
- 缓存章节、离线阅读

**验收**：不依赖手机，从书架打开一本书，连续阅读 30 分钟，退出重进回到原页；App 端能看到相同进度。
（P1.1 阅读闭环已真机通过；P1.2 离线缓存已实现，待真机验收。）

### P2 · 体验完善（3–4 周）

- 书库/搜索/文件夹
- 封面、图片、目录抽屉
- 主题、排版设置、状态栏
- 书签；笔记/划线（P2 后半）
- 刷新策略调优、残影处理
- 错误恢复、下载管理

**验收**：日常使用无需 KOReader；连续翻页残影可接受；图片书可读。

### P3 · PDF 与增强（3–4 周）

- [x] PDF 下载/续传、内置轻量渲染、缩放/裁边（v0.10.0，待真机验收）
- [x] 离线缓存（文字/EPUB/TXT 当前章起到书末的章节+插图，best-effort 封面/书签/笔记）与手动删除，合并 PDF 下载管理（v0.11.0；v0.11.6 改为当前章起，待真机验收）
- [x] 唤醒进度同步：阅读页每次真正唤醒后拉取服务器进度，其他设备推进则自动跳转并整屏刷新，否则保留并补推本地未同步翻页（v0.11.6，待真机验收）
- [x] 真机反馈修复：顶部快速设置/下滑、面板圆角底边、5% 步进整屏进度与离线管理页按需重绘、PDF `mmap` 按需读取（v0.11.1，待真机验收）
- [x] 第二轮真机反馈：PDF 解析按 token 实际长度分配（修复大扫描件 OOM）、`fill_rect` 裁剪与面板底边、按钮居中与小字号副文本（v0.11.2，待真机验收）
- [x] 第三轮真机反馈：快速设置空白点按不刷新、设置页底部说明、屏内键盘大小写切换（v0.11.3，待真机验收）
- [x] 第四轮真机反馈：设置页「返回 Kindle」入口、取消全部界面长按返回、书签/笔记页补返回按钮（v0.11.4，待真机验收）
- [x] 第五轮真机反馈：飞行模式仅开关响应点按、Wi-Fi 已连接显示正确 SSID（v0.11.5，待真机验收）
- [x] 局部刷新优化：仅局部内容的界面更新改用局部刷新并周期清残影，首屏/切换/排版等仍整屏（v0.11.7，待真机验收）
- [x] 文字配色校正：正文纯黑/夜间纯白，副标题与次要说明统一比正文浅一档，快速设置/键盘调色板同步（v0.11.8，待真机验收）
- [ ] 阅读统计（本地）
- [~] 服务端笔记同步（在线 CRUD 已有；离线只读，待做离线 outbox）
- [x] 可选：开机直达（v0.12.0，KUAL 启用/关闭脚本，upstart `framework_ready` 单次启动，自动备份/恢复）
- [ ] KPM 打包

**验收**：50 MB PDF 可打开、翻页 < 1.5 s；休眠唤醒正常。

### P4 · 可选“接管系统”（风险项）

- [x] upstart 自启、隐藏原厂首页、恢复脚本（v0.12.0）
  - `package/extensions/lightreader/enable-autostart.sh` 写入 `/etc/upstart/lightreader.conf`
    （`start on framework_ready`，`task`，单次运行；启动 `lightreader.sh` 时设置 `LR_AUTOSTART=1`）；
  - 已有同名文件先备份到 `/mnt/us/lightreader/autostart-backup/`，`disable-autostart.sh` 删除或恢复；
  - `lightreader.sh` 退出前写 `/tmp/lightreader-autostart-done`，防止「返回 Kindle」后同一开机周期内再次拉起；
  - 不改引导分区，保留 KUAL/SSH；写系统分区时临时 remount rw，结束恢复 ro。
- [ ] OTA 屏蔽
- [ ] 安装包/升级机制（KPM）

**验收**：开机 10 秒内进入轻阅读；可一键恢复原系统。

总工期：**2.5–4 个月**（业余），其中 P1 是关键路径。

---

## 7. 风险与对策

| 风险 | 影响 | 对策 |
| --- | --- | --- |
| 章节 HTML 结构未知 | 解析/排版错乱 | 先抓 3 本书样本（EPUB/TXT/图片书），做 golden test |
| 旧工具链/glibc | 二进制无法启动 | 用 kindlepw2 工具链；先跑 Hello World 验证 ABI |
| 512 MB 内存 | PDF/大章节 OOM | 限制缓存；逐页渲染；监控 RSS |
| 单核 CPU | 翻页慢 | 预排版当前章；避免重复布局；A2 刷新 |
| 触摸坐标/旋转 | 点击错位 | 用 FBInk state + 校准配置；打印原始坐标 |
| 屏保/休眠 | 阅读中被系统打断 | 启动器与 `src/power.c` 管理 `preventScreenSaver`；v0.9.0 已实现主动休眠与唤醒重绘（待真机验收） |
| 无键盘 | 登录/搜索难 | MVP 用配置文件；P2 再做键盘 |
| 服务端不可改 | 无法 OPDS/原文件 | 适配章节 HTML + pdf_stream；缓存章节 |
| 版权/许可 | 分发受限 | FBInk GPLv3、MuPDF AGPLv3；自用或开源 |
| 字体授权 | 不能随意分发 | 思源/霞鹜按许可证；保留 LICENSE |

---

## 8. 已确认 / 仍待确认

已确认（2026-12-13）：

1. **机型**：Kindle Paperwhite 3（KPW3，第 7 代），1072×1448，512 MB RAM，固件 5.16.2.1.1。
2. **构建环境**：只有 Windows，编译交给 GitHub Actions（`kindlepw2` 工具链）。
3. **MVP 优先级**：文字章节 + 进度同步优先；PDF 放 P3。
4. **接管程度**：先与原生系统共存（KUAL 启动），P4 再讨论开机直达。

仍待确认：

1. **越狱/KUAL 状态**：是否已越狱并装好 KUAL？没越狱则连 P0 都无法上机验证。
2. **样本**：一本书的 `/toc`、一章 `/chapter` 返回（脱敏）+ 一张 App 阅读页截图。这决定 HTML 解析器的第一版。
3. **P0 探针结果**：`logs/probe.txt` 的实际内容（framebuffer 是否 1072×1448/8bpp、触摸设备编号）。

---

## 附录 A：现有 API 适配表

| 接口 | 用途 | 备注 |
| --- | --- | --- |
| `POST /api/auth/login` | 登录 | `{username,password}` → `{token,user}` |
| `GET /api/auth/verify` | 启动校验 | 401 重新登录 |
| `GET /api/books?in_bookshelf=1&limit=1000` | 书架 | `BookItem[]` |
| `GET /api/books?latest=1&limit=&offset=` | 最近 | 分页 |
| `GET /api/books/{id}/detail` | 详情 | `BookItem` |
| `GET /api/books/{id}/toc?stream=true` | 目录 | SSE：progress/complete/error |
| `GET /api/books/{id}/chapter/{i}` | 章节 | `{content}` HTML |
| `GET /api/books/{id}/image?path=` | 章节图片 | `token` 查询参数 |
| `GET /api/books/{id}/pdf_stream` | PDF | Range |
| `GET /api/books/{id}/progress` | 读进度 | `BookProgress` |
| `PUT /api/books/{id}/progress` | 写进度 | 见下 |
| `GET /api/books/{id}/bookmarks` | 书签 | P2 |
| `POST /api/books/{id}/bookmarks` | 加书签 | P2 |
| `GET /api/notes/{bookId}` | 笔记 | P2 |
| `GET /api/books/{id}/cover` | 封面 | `token` |
| `GET /api/preferences/reader/settings/mobile` | 默认排版 | 可选 |
| `POST /api/ai/explain` | AI 释义 | 可选，不推荐 MVP |

进度请求体（与 App 一致）：

```json
{
  "chapter_index": 12,
  "chapter_title": "第二章",
  "chapter_percent": 36.5,
  "progress_percent": 12.3,
  "scroll_top": 0
}
```

## 附录 B：章节 HTML 解析清单

- [x] `<p>` / `<div>` 段落（块级标签统一转换行）
- [x] `<br>` 换行
- [x] `<h1>`–`<h6>` 标题（按块级处理，暂不加粗/放大）
- [ ] `<b>/<strong>` 粗体（不做字形合成，保留原字重）
- [ ] `<i>/<em>` 斜体
- [ ] `<u>` 下划线
- [ ] `<blockquote>` 缩进（只当作块级换行）
- [ ] `<ul>/<ol>/<li>` 列表（只当作块级换行，不画项目符号）
- [ ] `<hr>` 分隔线（只当作换行）
- [x] `<img src>` 图片（含相对路径；`data-src` 回退、`data:` 丢弃、外链跳过）
- [ ] `style="text-align/text-indent/font-size/font-weight"`
- [x] HTML 实体
- [x] 非法/未知标签降级
- [ ] 超长章节分段加载（当前整章一次拉取与分页）

## 附录 C：开机直达（P4）思路

1. 保留 KUAL 与 SSH，确保可恢复。
2. 新增 `/etc/init/lightreader.conf`：
   ```
   start on started framework
   respawn
   exec /mnt/us/lightreader/lightreader.sh
   ```
3. 或在原厂启动脚本末尾追加（先备份）。
4. 提供 `uninstall.sh` / 恢复镜像说明。
5. 不要修改引导分区；不要停 `cvm`（除非确认电源/Wi-Fi 管理方案）。

> 注意：KPW3 系统分区只剩几十 MB，且固件已停更；任何 rootfs 修改都要先备份。
