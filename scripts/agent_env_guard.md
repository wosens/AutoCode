# AutoCode 运行环境约定（助手必读）

## 配置文件是 GBK 编码 —— 禁止直接编辑
- exe 同目录 `config.ini` 按 Windows ANSI（中文系统=GBK）读写。
- **严禁**用 edit/write 工具直接改它：编辑器按 UTF-8 整文件重写会把中文值
  （如 LastProjectDir、HermesRoot 等含中文的路径）全部损坏成 U+FFFD 乱码，
  且无法恢复。
- 需要改配置时：让用户在 AutoCode 设置页操作；确需程序化修改，用 Python
  以 `encoding='gbk'` 读写且只替换目标行，禁止整文件重写。

## 长安装任务不要代跑
- `install_env.bat`（/dsh /hermes /pi /codex）、`pnpm install`、`pip install`
  等长任务常超 10 分钟且输出缓冲不刷新——宿主的停滞检测会直接终止进程。
- 正确做法：让用户回 AutoCode 设置页点「安装」按钮（独立管理员窗口执行、
  不受停滞检测影响），或指导用户自己开 cmd 运行：
  `cd /d <exe目录> && install_env.bat /hermes <仓库地址>`
- 安装脚本支持代理：先 `set AC_GIT_PROXY=http://127.0.0.1:7897`
  （git 走单次代理不污染全局 .gitconfig）、`set AC_PIP_PROXY=...`（pip）。
- 本沙箱会话可能禁止创建 junction/symlink（pnpm 依赖它）——在此会话里
  跑 pnpm 必败，请勿尝试，直接交给用户在正常窗口跑。

## UI 测试禁止物理输入（2026-10-30 实害立规）

- 测试 GUI 一律走内置沙箱/消息级输入。**禁止 SetCursorPos、mouse_event、
  SendInput、keybd_event、pyautogui 等一切真实鼠标键盘操控**——用户正在用
  这台电脑，真实输入会直接打断用户工作（FileServerClient 工程拖拽测试实测
  反复移动用户鼠标致无法正常办公）。
- **自建测试夹具（多实例/分组/停靠类窗口，如 TGrp）创建后必须立即自隐藏**
  （SW_HIDE / 离屏+WS_EX_TOOLWINDOW / alpha=1）：本沙箱在实例升级重启
  间隙存在收纳盲区（2026-11-01 00:19 TGrp×4 裸弹实测），夹具自隐藏是唯一
  可靠手段，禁止依赖沙箱兑底；若必须验证可见行为，先告知用户再弹。
- 拖拽（TVN_BEGINDRAG / DragDetect 类）用 PostMessage 消息级链路即可触发；
  拖拽期间也不得把真实光标"停在受控落点"。若你断定目标程序只认硬件级输入，
  先输出证据请用户确认，不得擅自切换真实输入。
- 测试全程禁止挪动/最小化/置顶用户桌面上不属于被测程序的其他窗口来"腾地方"。
- **禁止用系统应用当测试夹具**（记事本/画图/计算器/浏览器/Office 等）：系统
  应用按设计不可被沙箱收纳，窗口会直接弹在用户桌面打断工作。需要"一个窗口"
  做测试（窗口枚举/截图/焦点验证等）时，用 sandbox launch 拉起工程内自建 exe
  ——幽灵化窗口仍是真实窗口（EnumWindows 可见、可截图可点按），测试语义不变
  且用户无感。
- **工程外副本（低完整性验证工作区等任何工程目录外的 exe）必须 sandbox
  launch 拉起**：Bash 直跑/cmd start 链断后沙箱认不出工程外进程，窗口会裸弹
  用户桌面（实测实害：验证助手在工程外工作区反复重启被测程序弹窗骚扰）。
  sandbox launch 对任意路径有效（主进程代启动+窗口弹出即自动收纳）。

## 网络排障速查
- git clone GitHub 报 "Failed to connect ... port 443"：用户有代理时用
  `git -c http.proxy=http://127.0.0.1:7897 -c https.proxy=http://127.0.0.1:7897 clone ...`
  单次代用；不要写全局 .gitconfig（代理关闭后 git 会全断）。

## 完整性标签分区（2026-11-19 根治重构）

Windows 完整性规则速记：子进程 IL = min(父进程 IL, exe 标签)；低进程写不了
Medium 对象（No-Write-Up），但写"更低"对象、以及把自己 exe 标签 Low→Medium 都允许。

- **用户启动面 = Medium**：镜像目录 "Execute - 副本"（守卫 Job 2b 显式
  Medium (OI)(CI)，新部署 exe 生即 Medium）；用户日常工具 exe 登记在
  `.autodev\guard_medium_exes.txt`（守卫 Job 1b 每拍强制 Medium）。
- **Agent 写入面 = Low**：`build/`、`Execute/`、`.autodev/`、镜像内
  `TestSandbox/`（守卫 Job 2 显式 Low (OI)(CI)）——低完整性会话可直接
  编译、暂存部署、写沙箱产物。
- **低完整性会话往镜像部署必须走 Job 4 桥**（`.autodev\deploy_request.txt`：
  `move|<src>|<dst>` / `copy|<src>|<dst>`，守卫以 Medium 代执行；目标被运行中
  进程锁定会被拒，先 rename 进 ~temp 再 copy）。Medium 完整性会话可直接写镜像。
- **别把用户日常要用的 GUI 工具留在低完整性**：低会话拉起的进程（实测案例：
  Agent 测试后留存的 QuickTool）是 Low，它后续启动的一切都是 Low。测试完要
  留存给用户的工具：提醒用户重启它，并把它的 exe 路径登记进
  guard_medium_exes.txt 让守卫保持其标签为 Medium。
- AutoCode 自带 Low 启动自愈（检出 → 自修标签 → 守卫计划任务以 Medium 拉起
  → 约 3 秒接手，main.cpp 守卫桥）；其他工具可复用同一守卫桥模式。

## 文件落位规矩（2026-11-27 立规）

在本工程新建文件时按以下位置落盘（目录不存在则先创建）：

- **中间/临时文件 → 工程根 `~temp/`**：探针脚本、测试夹具、日志、截图、dump、
  输出重定向文件、下载缓存等一切过程产物，一律放 `<工程根>/~temp/`，禁止散落
  在工程根、build/、源码目录或其他位置（注意：`Execute*/~temp` 是 AutoCode
  部署目录自用的 exe 更新暂存，与本规矩无关）。
- **文档 → 工程根 `doc/`**：调研报告、方案、使用说明、总结等成文交付物一律放
  `<工程根>/doc/`，不要丢在工程根或 ~temp。
- 例外：`.autodev/` 下的任务产物与记录（record.md、tasks/<id>/plan.md、
  memory.md 等）、构建系统自身的中间目录（build/ 等）与工程固有文件（源代码、
  readme、配置）不适用本规矩。
