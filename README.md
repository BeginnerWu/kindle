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

## 三条关键结论

1. **APK 装不进 Kindle。** Kindle 是 ARM Linux，不是 Android；那个 APK 只是 Capacitor/WebView 壳。
2. **不需要写 EPUB 解析器。** 服务端已经把书拆成「目录 + 章节 HTML + 图片」，Kindle 端只需要一个 **HTML 子集排版引擎**。
3. **越狱是前提。** KPW3 只能跑亚马逊签名的程序；越狱 + KUAL 才能运行自编译二进制。

## 架构

```
Kindle (C, armel)
  UI Shell  ──  HTML 排版引擎（Gumbo + FreeType）──  FBInk / evdev
                     │
                     └── 现有 API：登录 / 书架 / 目录 / 章节 HTML / PDF / 进度
```

- 章节：`GET /api/books/{id}/chapter/{i}` 返回 HTML → 本地解析、断行、分页
- PDF：`GET /api/books/{id}/pdf_stream`（支持 Range）→ MuPDF
- 进度：`GET/PUT /api/books/{id}/progress`，字段与 App 完全一致
- 登录：MVP 用 USB 编辑 `config.ini`，不在墨水屏上做键盘

## 仓库结构

```
CMakeLists.txt                      构建入口
cmake/toolchain-kindlepw2.cmake     armel 交叉编译工具链
src/main.c                          P0 探针（内核 / framebuffer / 触摸设备）
package/                            KUAL 安装包素材
  extensions/lightreader/*.xml|json|sh
  config.ini.example
  INSTALL.txt
tools/fetch-sample.ps1              抓取真实 toc / chapter / progress 样本
.github/workflows/build.yml         CI：host 自检 + 交叉编译 + 打包
docs/native-design.md               主设计：设备约束、模块、排版、刷新、里程碑
docs/install.md                     从 Windows 到 KPW3 的构建与安装
docs/jailbreak.md                   KPW3 越狱备忘（WinterBreak / LanguageBreak + KUAL）
docs/apk-analysis.md                APK / HarmonyOS 工程拆解、功能与 API 清单
docs/design.md                      备选方案（KOReader），仅作对照
```

## 当前进度（P0 代码就绪，待上机验证）

- [x] 交叉编译链路：CMake + `kindlepw2` 工具链 + GitHub Actions（首次构建需你推送到自己的仓库）
- [x] 探针程序：打印内核、framebuffer（1072×1448 / 8bpp / `mxc_epdc_fb`）、触摸输入设备
- [x] KUAL 安装包结构与启动脚本（`lightreader.sh`，含屏保抑制与恢复）
- [x] 无 GUI 时用 `eips` 把探针结果画到屏幕上（`showfile.sh`）
- [x] 数据目录 `/mnt/us/lightreader/`，升级不覆盖配置与缓存
- [ ] 在真机上确认 `result: ok`（等你的 `probe.txt`）

下一步是 P1：登录 → 书架 → 目录 → 章节 HTML → 排版 → 翻页 → 进度回写。

## 怎么开始

1. 看 [docs/install.md](docs/install.md)：推到 GitHub、下载 Actions 产物、拷进 Kindle。
2. 在 Kindle 上跑「设备探针」，把 `probe.txt` 的内容发我 —— 用来确认 ABI、framebuffer 与触摸设备编号。
3. 在能访问服务器的 Windows 上抓一份真实样本（脱敏后再提交）：

   ```powershell
   powershell -ExecutionPolicy Bypass -File tools\fetch-sample.ps1 `
       -Server http://192.168.1.10:8000 -User yourname
   ```

   产出 `docs\samples\<bookId>\`：`toc.json`、`chapter0.html`、`progress.json`。
   这三个文件决定 P1 里 HTML 解析器与进度映射的真实需求。
4. 之后进入 P1，先做「打开一本书 → 连续读 30 分钟 → 进度与手机端一致」。

## 里程碑

| 阶段 | 内容 | 估算 |
| --- | --- | --- |
| P0 | 工具链、探针、KUAL 打包 | 代码就绪，待上机 |
| P1 | 登录、书架、目录、章节排版、翻页、进度 | 3–4 周 |
| P2 | 书库/搜索、封面图片、主题排版、书签、刷新调优 | 3–4 周 |
| P3 | PDF（MuPDF）、笔记、下载管理 | 3–4 周 |
| P4 | 开机直达（可选，含恢复脚本） | 1 周 |

详细设计见 [docs/native-design.md](docs/native-design.md)。
