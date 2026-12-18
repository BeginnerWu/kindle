# 轻阅读 Kindle 原生版 · 技术设计

版本：v0.8.3（2026-12-18）
路线：**从零写原生阅读器（C/C++）**
设备假设：**Kindle Paperwhite 3（KPW3，第 7 代，2015）**，固件 **5.16.2.1.1**
服务端：**不能改**，只适配现有 HTTP API

> “KW3”我按 KPW3 理解；如果你指的是 Kindle Keyboard 3（K3）或其他机型，结论会差很多，需先确认。

---

## 0. 实现状态与偏差（2026-12-18 更新）

P0 已在真机（KPW3 / 5.16.2.1.1）验证通过：framebuffer 为 `1072x1448, 8bpp, line_length=1088, mxc_epdc_fb`，
触摸为 `/dev/input/event1`（`cyttsp4_mt`，坐标范围与屏幕一致，无需变换）。

P1.1（v0.3.0，v0.4.1 修复，v0.8.1 调整导航，v0.8.3 登录页）：首次启动或未保存登录信息时
弹出登录页（服务器地址 / 用户名 / 密码，屏内键盘输入）；登录成功后把 `[server]` 的
`url/username/password` 保存到 `config.ini`，再次启动直接自动登录、不再弹登录页。
书架选书后**直接进入上次读到的页面**（不再先停在目录），需要目录时点阅读页中间打开菜单后点「目录」。
触摸导航（v0.8.1 起）：阅读页点中打开菜单，菜单「关闭」直接回书架（不再有顶部返回图标）；
菜单「目录」进目录页，目录页点顶部/长按回书架；长按阅读页与上下滑均不处理。
阅读页右翻到章末自动进下一章、左翻到章首自动退上一章。进度进入时按
`chapter_index + chapter_percent` 还原。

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
- 阅读页点横向中间 20% 打开菜单（v0.7.0 起 2×4；v0.8.0 曾加顶部返回图标，v0.8.1 删除并改由
  「关闭」直接回书架），点菜单外区域或长按关闭；长按在菜单/设置/书签页一律返回阅读页。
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
  的主题把纸色/墨色改成灰阶（如 light 249/31），翻页在面板上零像素变化；同时旧的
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
- 快速设置浮层（`src/quickpanel.c` + `src/hw.c`，v0.8.2）：任意界面点顶部 48px 区域弹出深色
  Kindle 风格面板，关闭时恢复原画布（底层页面无需重绘）；飞行模式是唯一无线开关，Wi-Fi 卡片
  仅显示状态并进入网络列表（点网络连接，加密网络用 IME 输入密码）；亮度滑条/± 调节背光；
  「设置」进入服务器设置（编辑 `[server] url` 并重连）、用户管理（显示当前账号，点「切换账号」弹出登录页，
  登录成功后保存新账号并重新登录）与「关于本机」（设备名称/型号/固件/序列号与存储用量）；
  「同步」重新登录并推送 pending 进度。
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

v0.8.2（2026-12-18 快速设置浮层、系统设置与行尾三点）：
- 行尾「选项」按钮改为三个黑色小圆点：`app_draw_more_dots()` 居中画在原来的命中矩形内
  （点击区域不变），仍用于书架文件夹列表与书库列表；半径 `line_h / 16`（默认 40 字号下 4px）、
  间距 `radius * 4`；`ui.c` 新增带 4×4 子像素覆盖混合的 `lr_canvas_fill_circle()`，避免小圆点锯齿。
- 快速设置浮层 `src/quickpanel.c` + `src/quickpanel.h`：任意界面点顶部 48px 区域弹出，
  用已确认的深色 Kindle 风格面板（圆角底部、卡片、开关、图标均由 8bpp 画布图元绘制）；
  打开时保存底层画布并压暗 50%，关闭时（`收起`、面板外、顶部区域、长按）直接恢复原画布并全刷，
  底层页面无需重绘。状态机 `QP_MAIN / QP_WIFI / QP_SETTINGS / QP_SERVER / QP_USER / QP_ABOUT`：
  - 飞行模式是唯一无线总开关；Wi-Fi 卡片无开关，只显示状态并进入网络列表；列表显示信号格、
    加密锁、当前连接，开放网络直接连接，加密网络用 IME 输入密码，底部「刷新列表」重扫；
  - 亮度卡片 `-` / `+` 每次 ±1，滑条可点按或拖动（支持左右滑动事件），写回硬件背光；
  - 「同步」重新登录并调用 `sync_pending_progress()`，页脚显示结果；
  - 「设置」进入设置页：服务器设置（编辑 `[server] url` → `lr_config_save_server()` → 重连）、
    用户管理（v0.8.3 改为当前账号 + 「切换账号」弹登录页）、关于本机（设备信息 + 存储用量）。
- 触摸全局过滤：`touch.h/touch.c` 新增 `lr_touch_filter_fn`、`lr_touch_set_filter()` 和
  `lr_touch_wait_raw()`；原 `lr_touch_wait()` 先交给过滤器，过滤器返回 1 表示事件已消费并继续等
  下一个手势；浮层内部用 raw 等待避免递归。`lr_quickpanel_init()` 在 `lr_app_run()`（登录成功/网络
  初始化后）与本地阅读 `lr_reader_run()` 安装过滤器；`lr_quick_hooks` 提供 `sync`、`apply_account`、
  `stopped` 回调，`stopped` 让 SIGTERM 也能关闭已打开的浮层；IME 等模态输入期间用 `busy` 暂停拦截。
- 硬件适配 `src/hw.c` + `src/hw.h`（只依赖 libc，不链接新库）：
  - Wi-Fi：`lipc-get-prop/set-prop com.lab126.wifid enable` 开关无线；`wpa_cli -i wlan0
    status/scan/scan_results/add_network/set_network/select_network/save_config` 读取当前连接、
    扫描并按信号强度（dBm→1..4 格）去重排序、连接开放/WPA 网络；SSID/密码经 shell 单引号转义；
  - 背光：优先 `lipc-get-prop/set-prop com.lab126.powerd flIntensity`（上限读 `flMaxIntensity`，
    缺省 24），不可用时回退 `/sys/class/backlight/max77696-bl/brightness`（按 `max_brightness` 换算）；
  - 设备信息：设备名 `lipc com.lab126.system deviceName`、型号 `/proc/device-tree/model`、
    固件 `/etc/version.txt`、序列号 `/proc/usid`（中间脱敏为 `XXXX XXXX **** XXXX`）并各有 lipc 回退；
  - 存储：`statvfs(lr_data_dir())` 计算总量/已用/可用，递归统计 `cache/` 作为轻阅读缓存，
    其余记为其他数据（含系统占用）；关于本机以进度条 + `GB/MB` 文本显示。
- 配置写回 `config.c/h`：原 `save_reader_keys()` 泛化为 `save_section_keys(path, section, ...)`，
  新增 `lr_config_save_server()` 只改写 `[server]` 的 `url/username/password`，保留注释、其他 section
  与键，仍走 `.tmp` + `rename` 原子替换（`config_test` 继续通过）。
- IME 符号页（`k_symbols3`）为输入 URL/账号密码补充 ASCII `. / : - _`（保留 `@ #` 与中文标点行）。
- 模拟器：`sim/stubs_hw.c` 提供可复现 Wi-Fi/背光/设备/存储桩（`SIM_WIFI`、`SIM_BLACKLIGHT`、
  `SIM_WIFI_SSID`、`SIM_DEVICE_*`、`SIM_SERIAL`）；`sim/run.py` 在启动前加载复用数据目录里的
  `config.ini` 以验证登录信息持久化；新增 `quickpanel*`、`login*` 场景；`sim/build.sh` 编译真实
  `quickpanel.c/login.c` 并链接 `stubs_hw.c`。

v0.8.3（2026-12-18 登录页、保存登录信息与切换账号）：
- 新增 `src/login.c` + `src/login.h`：`lr_login_show(scr, cfg, config_path, heading, allow_cancel,
  token_out, token_cap, stopped)` 全屏登录页，字段为服务器地址 / 用户名 / 密码，点字段调 `lr_ime_edit()`
  编辑，密码框只显示 `*`；点「登录」先校验三项非空、拒绝 `https://`、给不带 scheme 的地址自动补
  `http://`，再 `lr_net_init()` + `lr_api_login()`；成功后把三键写回 `*cfg` 与 `config.ini`（
  `lr_config_save_server()`），并把 token 交给调用方。`allow_cancel` 时显示「返回」按钮（长按也可取消）。
  页面底部不显示保存提示文字。返回 1=登录成功、0=取消、-1=收到退出信号。
- 启动流程 `lr_app_run()`：`config.ini` 缺 `url/username/password` 时显示登录页（不再提示
  「请先填写 config.ini」退出）；已保存的服务器地址解析失败也进登录页让用户修正；登录成功后用返回的
  token 初始化 `a.net` 并设置 `skip_login_once`，`connect_server()` 首次直接跳过重复登录；使用保存的
  完整账号时**不弹登录页**，仍按原逻辑自动登录（失败有缓存进离线书架、无缓存走登录失败提示）。
- 用户管理页（`quickpanel.c`）：显示当前账号卡片（用户名 + `已登录 · 服务器`）和「切换账号」按钮；
  点击后 `lr_login_show(..., "切换账号", allow_cancel=1, ...)` 弹出登录页（预填当前服务器、清空
  用户名/密码，`busy=1` 暂停触摸过滤），取消保留原账号并提示「已取消切换账号」，成功后复制新配置、
  调 `apply_account` 重新连接并提示「已切换账号 · 用户名」。IME 与服务器设置仍可继续使用。
- 版本号 `LR_APP_VERSION` 同步升到 `0.8.3`；登录页/切换账号/自动登录/配置写回由模拟器场景
  `login`、`login_reopen`、`login_switch` 覆盖。

HTTP 是自写的 socket 客户端（`src/net.c`），只支持 `http://`：Kindle 固件里没有可链接的
TLS 库，`https://` 会在日志与屏幕上明确报错，等 P2 再考虑移植 mbedTLS。

实际实现与下文设计有几处**有意偏差**，以本文档其余章节为准时要先替换成这些结论：

| 原设计 | 实际实现 | 原因 |
| --- | --- | --- |
| FBInk 负责刷新 | 直接 `/dev/fb0` + `MXCFB_SEND_UPDATE`（`src/fb.c`） | 少一个 GPLv3 依赖；PW3 的 ioctl 结构已确认可用 |
| FreeType 光栅化 | `stb_truetype.h` 单头文件（`src/font.c`） | 不需要交叉编译第三方库，CJK 在 28–34px 下质量够用 |
| libjpeg/libpng 解封面 | `stb_image.h` 单头文件（`src/image.c`） | 同样不引入 `.so`；只需 JPEG/PNG/GIF/BMP |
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
│   │   ├── power.c / power.h      -- 防休眠、电量、Wi-Fi 状态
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
│   │   └── pdf.c / pdf.h          -- MuPDF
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

实际仓库（v0.8.3）采用扁平 `src/`，无 platform/gfx/doc/net/store/ui 子目录：`app.c`（书架/书库/
状态机与系统浮层回调）、`reader.c`（阅读/菜单/排版/书签/笔记/选择）、`quickpanel.c`（快速设置与
设置/关于本机）、`login.c`（登录页）、`hw.c`（Wi-Fi/背光/设备/存储）、`screen.c`、`ime.c`、
`touch.c`（手势与全局触摸过滤）、`ui.c`（8bpp 画布与圆点等图元）、`fb.c`、`font.c`、`text.c`、
`theme.c`、`config.c`、`cache.c`、`image.c`、`html.c`、`net.c`、`api.c`、`json.c`、`probe.c`、
`util.c`、`pinyin_data.c`；模拟器与场景在 `sim/`，不属于设备安装包。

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
| 翻页 | `GC16_FAST` + `UPDATE_MODE_PARTIAL` | 灰度快刷，只更新变化像素、不整屏闪 |
| 每 8 页 | `GC16` + `UPDATE_MODE_FULL` | 整屏闪一下清残影 |
| 首屏 / 章节切换 / 菜单 / 主题 / 排版 | `GC16` + `UPDATE_MODE_FULL` | 每次都重画整屏 |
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
  - 任意界面点顶部 48px 区域：打开快速设置浮层（v0.8.2；阅读页/菜单/设置/IME 等界面均生效，
    由 `touch.c` 的全局过滤器在事件分发给原页面之前拦截；浮层打开期间用 raw 读取自己的触摸事件）
  - 所有界面不显示页脚（v0.8.1 起；快速设置浮层内部仍保留一行结果/操作提示）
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
- HTTPS：内置 CA 或提供 `insecure=1` 配置；`lr.local` 在 Kindle 上可能无法解析，建议直接填 IP。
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

配置文件仍是 `/mnt/us/lightreader/config.ini`，但 v0.8.3 起首次无需 USB 手改：

```ini
[server]
url = http://192.168.1.10:8000
username = yourname
password = yourpass
insecure_tls = 0

[reader]
font_size = 40
line_height = 1.65
margin_h = 56
margin_v = 52
theme = light
```

启动流程（实际实现）：

1. `main.c` 初始化数据目录并 `lr_config_load()`；缺少 `url/username/password` 任一为空时
   `lr_app_run()` 显示全屏登录页（`src/login.c`），不再要求 USB 预填。
2. 登录页用屏内键盘编辑三项；提交时校验 URL（可省略 `http://` 自动补全，拒绝 `https://`）、
   调用 `POST /api/auth/login`；成功后把 `[server]` 三键原子写回 `config.ini`
   （`lr_config_save_server()`），并把 token 放在内存 `lr_net.token` 中（**不落盘 token**）。
3. 首次登录的 token 由 `lr_net_init()` 带入并跳过 `connect_server()` 首次重复登录；之后拉书架进入首页。
4. 再次启动时若 `config.ini` 已有完整登录信息，直接自动登录，不弹登录页；登录失败有缓存则进离线书架
   （标题标「离线」），无缓存走「登录失败」提示/重试。token 过期时按既有 401 重登逻辑重新调用登录接口。
5. 快速设置 → 设置 → 服务器设置可改 `[server] url` 并重连；用户管理 →「切换账号」弹出同一个登录页
   （带「返回」，取消保留原账号），成功后保存新 `[server]` 三键并重新连接。
6. 模拟器场景：`sim/scenarios/login.txt`（首次启动登录并保存）、`login_reopen.txt`（复用数据目录
   验证自动登录）、`login_switch.txt`（切换账号/取消/成功）。登录页底部不显示任何“保存到 config.ini”
   提示文案。

### 4.11 PDF

- 下载：`GET /api/books/{id}/pdf_stream`，支持 Range；保存 `.part`，完成后重命名。
- 渲染：MuPDF `fz_open_document` → `fz_load_page` → `fz_run_page` 到 1072×1448 的 pixmap（灰度）。
- 页面缓存：当前页 ±1；翻页时释放远端页。
- 缩放：适合宽度 / 适合页面 / 手动缩放；裁边（P1）。
- 进度：`page / page_count * 100`，映射到 `chapter_index=0`、`chapter_percent`。
- 内存：MuPDF 上下文 + 页面位图约 10–30 MB；在 512 MB 上可行，但要避免同时缓存多页大图。
- 许可：MuPDF 是 **AGPLv3**；自用无碍，分发需开源或商业授权。可替换为 PDFium（BSD）但体积更大。

### 4.12 电源与系统集成

- 启动时：
  ```
  lipc-set-prop com.lab126.powerd preventScreenSaver 1
  ```
  防止阅读时弹出屏保。
- 退出时恢复原值。
- 空闲休眠：MVP 不做主动休眠；依赖系统电源键。唤醒后收到输入事件，重绘当前页。
- 电量：`lipc-get-prop com.lab126.powerd status` 或 `/sys/class/power_supply/...`。
- 时间：`time()` + 本地时区。
- Wi-Fi：v0.8.2 起系统集成模块 `src/hw.c` 直接控制：`lipc-get-prop/set-prop com.lab126.wifid enable`
  作为飞行模式/无线唯一开关；`wpa_cli -i wlan0` 负责当前连接查询、扫描（dBm→1..4 格）、
  加密网络密码连接与 `save_config`；同步/重连前仍会检查无线状态。
- 前光：`lipc com.lab126.powerd flIntensity`（`flMaxIntensity` 取上限，缺省 24）读取/设置，
  无 lipc 时回退 `/sys/class/backlight/max77696-bl/brightness` 并按 `max_brightness` 换算。
- 系统/存储信息：设备名、型号（`/proc/device-tree/model`）、固件（`/etc/version.txt`）、
  序列号（`/proc/usid` 脱敏）及 `statvfs(lr_data_dir())` 总/用/余量与 `cache/` 递归大小，
  供「关于本机」页显示。
- 顶层入口：`lr_quickpanel_init()` 在应用与本地阅读器启动时给触摸设备安装过滤器；浮层打开时
  保存/恢复底层画布并压暗背景，模态输入（IME/登录页）期间暂停过滤，退出信号通过 `stopped` 回调打断等待。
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

- 只使用黑白灰；主界面 1px 边框、无阴影/动画；快速设置浮层是例外：深色面板（Paper 26 左右）
  带 28px 底部圆角、圆角卡片/开关/矢量图标，仍为 8bpp 灰度。
- 正文默认：字号 40、行高 1.65、左右 56、上下 52、两端对齐（一行约 24 字）。
- 主题：简白 `light`、羊皮纸 `sepia`、夜间 `dark` 三套（`theme.c`）。
- 图标：面板内约 64×64 几何图标（飞机/ Wi-Fi 弧线/齿轮/同步双箭头/服务器/用户/信息），2–5px 描边。
- 点击区 ≥ 48px，顶部快速设置热区 48px。

### 5.5 关键界面状态

- 首次启动：全屏登录页（服务器地址 / 用户名 / 密码 + 登录按钮；缺省登录信息时弹出，
  登录成功写入 `config.ini`，再次启动自动登录不再弹出；不显示底部保存提示）。
- 登录失败：登录页原地显示「登录失败：…」或「服务器地址无效」，可重试或修改输入。
- 切换账号：用户管理 →「切换账号」弹出带「返回」的登录页；取消不改原账号。
- 快速设置：深色下拉浮层（飞行模式 / Wi-Fi / 设置 / 同步 / 亮度 / 设置子页 / 关于本机），
  关闭后恢复原界面；行尾更多操作显示三个黑色小圆点。
- 书架为空：一句话 + 长按退出；书库为空显示空列表。
- 章节加载：静态文字（无旋转动画）。
- 网络失败：已缓存章节可继续读；标题/页眉标「离线」。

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

- PDF 下载/续传、MuPDF 渲染、缩放/裁边
- 阅读统计（本地）
- 服务端笔记同步
- 可选：开机直达、KPM 打包

**验收**：50 MB PDF 可打开、翻页 < 1.5 s；休眠唤醒正常。

### P4 · 可选“接管系统”（风险项）

- upstart 自启、隐藏原厂首页、恢复脚本
- OTA 屏蔽
- 安装包/升级机制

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
| 屏保/休眠 | 阅读中被系统打断 | `preventScreenSaver`；监听唤醒重绘 |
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
