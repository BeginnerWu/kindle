# KPW3 越狱备忘（2026-12）

> 这份文档只是把官方步骤整理成操作清单。**以 [kindlemodding.org](https://kindlemodding.org/) 和 Jailbreak Wizard 的当次说明为准**，固件支持范围会变。
>
> 适用设备：Kindle Paperwhite 3（KPW3，第 7 代，PW3），最终固件 **5.16.2.1.1**。
> 目的：装 KUAL，能运行本项目编译的 `lightreader`。

---

## 1. 先确认三件事

在 Kindle 上：**设置 → 设备选项 → 设备信息**

| 要确认 | 为什么 |
| --- | --- |
| 固件是不是 `5.16.2.1.1` | 这是 PW3 的最终版；LanguageBreak 要求 ≤ 这个版本 |
| 是否已注册 Amazon 账号、Kindle 商店能否打开 | WinterBreak 走商店入口；商店不可用就只能走 LanguageBreak |
| 能否接受恢复出厂（清空书和设置） | LanguageBreak **必须**恢复出厂；WinterBreak 不需要 |

**中国区设备注意**：亚马逊中国 Kindle 商店 2023 年已停服，未注册/无法注册的设备基本打不开商店 —— 这种情况下 WinterBreak 的 Mesquito 入口走不通，走 LanguageBreak。

用官方 Wizard 也可以直接给出结论：<https://kindlemodding.org/jailbreak-wizard.html>（输入序列号或机型 + 固件）。

---

## 2. 路线选择

| 条件 | 路线 |
| --- | --- |
| 已注册、商店能打开 | **WinterBreak**（Mesquito）——不丢数据 |
| 未注册 / 商店打不开 / 不想注册 | **LanguageBreak** ——必须恢复出厂 |
| 固件 > 5.16.2.1.1（PW3 不存在） | 不适用本页 |

另有一条 **WinterBreak2**（浏览器方案，`wb2.zip` + 访问 `https://penguins184.xyz/wb2`），由 Scam.Net / Penguins184 制作。它是否覆盖 PW3 + 5.16.2.1.1，以 Wizard 为准；不要凭猜测替代上面的判断。

---

## 3. 路线 A：WinterBreak

官方页面：<https://kindlemodding.org/jailbreaking/WinterBreak/>

1. **准备**：Windows PC、能传数据的 USB 线、7-Zip、Wi-Fi 已保存过。
2. **备份**：把 `documents/`（书、笔记、clippings）拷到电脑。这条路线不要求恢复出厂，但备份永远是对的。
3. **留空间**：根目录保持 ≥ 250 MB 空闲（后面装 KUAL/MRPI 用）。
4. **断网重启**：开飞行模式 → 重启 Kindle。
5. **下载**：<https://github.com/KindleModding/WinterBreak/releases/latest/download/WinterBreak.tar.gz>
6. **解压到电脑**（不要直接解压到 Kindle），然后把解压出来的**全部内容**拷到 Kindle 根目录（即 USB 盘符根目录）。有同名文件选替换。
   - 关键：隐藏文件夹 `.active_content_sandbox` 必须一起拷过去。
   - Windows 上用 7-Zip 解压后，用资源管理器**复制整个文件夹里的内容**；拷完用 PowerShell 确认：
     ```powershell
     Get-ChildItem E:\ -Force | Select-Object Name
     ```
     能看到 `.active_content_sandbox` 才算对。
7. **拔线**：安全弹出。
8. **进商店**：点首页购物车图标打开 Kindle 商店；提示是否关闭飞行模式时点 **Yes**。
9. **运行**：Mesquito 页面加载后，点 **WinterBreak** 图标。
10. **等待**：约 30 秒，屏幕会刷出一堆文字，然后 GUI 重启。没出现就按官方 troubleshooting 重来。
11. **收尾**：删掉根目录里 `update*.bin` / `update.bin.tmp.partial`（如果存在）。越狱已自动阻止更新。

商店报 “Unexpected error” 或只显示商店首页时，按官方 troubleshooting 的 **LocalStorage Replacement** 处理；最后手段才是恢复出厂。

---

## 4. 路线 B：LanguageBreak

官方页面：<https://kindlemodding.org/jailbreaking/Legacy/LanguageBreak.html>

> ⚠️ **会清空设备**（恢复出厂），先备份 `documents/`。
> ⚠️ LanguageBreak 有自己的专用 hotfix，必须在其它后续步骤之前装上。

1. 下载 LanguageBreak：<https://github.com/KindleModding/LanguageBreak/releases>
2. 解压到电脑（记住解压出来的 `LanguageBreak/` 目录和里面的 `update_hotfix_languagebreak.bin`）。
3. **恢复出厂**：设置 → 设备选项 → 重置。
4. 开机语言选择页：随便选一种语言。
5. 卡在 Wi-Fi 注册：选任意网络然后退出来（跳过注册）。
6. 搜索框输入 `;enter_demo` → 回车。
7. 重启（长按电源键 → 重启）。应进入演示模式；没进就看官方 troubleshooting（备选：根目录建空文件 `DONT_CHECK_BATTERY`，再输入 `;demo`）。
8. 演示模式里：跳过 Wi-Fi、随便填假信息；跳过搜索演示内容；选标准演示类型；在 “sideload content” 提示上按 Done。
9. 出现 misconfiguration 报错时，用官方手势绕过：**两指轻点，然后向左滑**。
10. 搜索框输入 `;demo` → 选 **Sideload content**（侧载内容）。
11. 连电脑，把 `LanguageBreak/` 里的内容**合并覆盖**到 Kindle 根目录；弹出。
12. 回到演示菜单，选 **Resell Device** → Yes/Resell。
13. 屏幕提示按电源键时：**立刻**再插上电脑，把 `LanguageBreak/` 内容再覆盖拷一次，安全弹出，然后按提示长按电源键。
14. 几秒后出现语言选择页：**选中文**（右侧列表倒数第二项，在 `p s e u d o t` 上面）。
15. Kindle 重启并刷出日志文字 → 已进入越狱状态。
16. **装专用 hotfix**：
    - 搜索框输入 `;uzb` → 回车（让 USB 可用）
    - 把 `update_hotfix_languagebreak.bin` 拷到根目录
    - 弹出，搜索框输入 `;dsts` → 选 **Update Your Kindle**
17. 如果仍停留在演示模式，用 `;demo` 菜单退出演示模式，恢复正常界面。

---

## 5. 装 KUAL + MRPI（两条路线都要做）

官方页面：<https://kindlemodding.org/jailbreaking/Legacy/post-jailbreak/installing-kual-mrpi/>

K5 及更新机型（含 PW3）用 **PEKI** 版 KUAL，不再用旧的 `.azw2`：

1. 下载 **MRPI**（Marek 版，页面上的 “MRPI (for modern devices)”），解压后把 `extensions/` 和 `mrpackages/` 两个文件夹拷到 Kindle 根目录。
2. 下载 **PEKI**（KUAL 的 K5+ 版本），解压出 `KUAL.sh` 和 `KUAL.jar`，拷到 Kindle 的 `documents/` 目录。
3. 安全弹出。书库里应出现 **KUAL** 条目，点开即可。

> 现代越狱（WinterBreak 2.x）会自动装 KPM（Kindle Package Manager）。但已有报告显示 **PW3 + 5.16.2.1.1 上 KPM / sh_integration 可能不正常**（KindleModding/WinterBreak issue #63）。所以：KPM 能用就用，不能用就走上面的 PEKI + MRPI，别在 KPM 上耗时间。

---

## 6. 验证

| 检查 | 期望 |
| --- | --- |
| 书库里有 KUAL | 越狱 + KUAL 都成功 |
| KUAL 能打开菜单 | 可以跑自制程序了 |
| 根目录没有 `update*.bin` | 不会误触发官方更新 |
| 老固件快速检查 | 搜索框输入 `;log`，有反应说明调试通道在（不同固件表现不一，仅作参考） |

之后就可以装本项目：见 [install.md](install.md)。

---

## 7. 风险与恢复

- **越狱会失去保修**，并可能影响部分 Amazon 服务；账号一般不受影响。
- **真正会变砖的是改系统分区/引导**。本项目的程序只写 `/mnt/us`，不碰这些。
- 恢复出厂可能让越狱失效（hotfix 在 rootfs，通常保留），需要重新确认 KUAL 是否还在；官方有 “Recovering From a Reset” 与 “Unjailbreaking Your Kindle” 页面。
- **不要**装来路不明的 hotfix / 固件 bin；只从 kindlemodding.org 与对应 GitHub Releases 下载。
- 越狱后不要再手动安装官方固件更新（PW3 已停更，本来也没有新固件）。

---

## 8. 参考

- KindleModding Wiki：<https://kindlemodding.org/>
- Jailbreak Wizard：<https://kindlemodding.org/jailbreak-wizard.html>
- WinterBreak：<https://kindlemodding.org/jailbreaking/WinterBreak/>
- LanguageBreak：<https://kindlemodding.org/jailbreaking/Legacy/LanguageBreak.html>
- KUAL & MRPI：<https://kindlemodding.org/jailbreaking/Legacy/post-jailbreak/installing-kual-mrpi/>
- What's Next（KPM / KOReader）：<https://kindlemodding.org/jailbreaking/whats-next/index.html>
