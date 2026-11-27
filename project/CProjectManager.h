#pragma once

#include <QObject>
#include <QString>
#include <QStringList>
#include <QList>
#include <QRect>
#include <QJsonValue>
#include <QMutex>
#include <atomic>

#include "CGuideFingerprintScanner.h"
// 2026.08.20 SDshModelEntry 迁至 core/CModelEntry.h（Pi 后端共用；见该头注释）。
#include "../core/CModelEntry.h"

class CAgentRunnerBase;
class CTaskInfo;


// FR-6：代码回退的历史版本元数据（一个备份快照的摘要）。
struct SBackupVersion {
    int      iSeq = 0;        // 版本序号（单调递增，0001 起）
    QString  sTime;           // 备份时刻（ISO，如 2026-08-13T14:22:01）
    QString  sStage;          // 备份时所处阶段（Develop/BugFix/CodeReview…）
    QString  sSummary;        // 修改内容摘要；首次备份为空（无上一版可对比）
    // —— 统一增量备份（doc/增量备份方案.md v3.1）新增字段 ——
    QString  sKind;           // stage|turn|rollback-pre；旧全量版本 = "legacy"
    QString  sOwner;          // 任务 id / "global"
    QString  sPrompt;         // kind=turn：该轮提问（截断 2000 字存量）
    int      iTarget = 0;     // kind=rollback-pre：即将回退到的目标 seq
    int      iFileCount = 0;  // manifest 文件总数（legacy=0，惰性不算）
    bool     bLegacy = false; // 旧全量快照（meta 无 files 字段）
};

// 两版本间的文件变动明细（DiffVersions 输出）。
struct SDiffEntry {
    QString sPath;             // 工程根相对路径（正斜杠）
    QString sChange;           // "mod"|"add"|"del"
    qint64  iSizeOld = 0;
    qint64  iSizeNew = 0;
};
struct SDiffResult {
    int iChanged = 0;
    int iAdded = 0;
    int iRemoved = 0;
    QList<SDiffEntry> aEntries;
};

#include <functional>

// ===== [PortableCore] CBackupStore —— 以下整段为可移植 CAS 存储核心，勿混入 AutoCode 业务依赖 =====
// （doc/增量备份方案.md v3.1 §4.1；无 Q_OBJECT → 无 moc、零构建系统影响；整类可拷贝复用）。
class CBackupStore {
public:
    // a_sBackupsRoot: 备份库根（AutoCode=<工程>/.autodev/backups）
    // a_sSourceRoot : 被备份的源码根（工程根）
    // a_bBom        : meta/notice JSON 是否写 UTF-8 BOM（AutoCode=true）
    CBackupStore(const QString& a_sBackupsRoot, const QString& a_sSourceRoot, bool a_bBom);

    // 备份范围谓词：返回 false 的相对路径不入库（宿主注入过滤策略；正斜杠相对路径，含目录）。
    std::function<bool(const QString&)> m_pfFilter;
    // 2026.08.23 文件级谓词：返回 false 的「文件」不入库/不被恢复触碰（只备份代码相关文件，
    //   中间文件与产物跳过；空=不过滤，PortableCore 独立复用时保持全量语义）。
    std::function<bool(const QString&)> m_pfFileFilter;
    // 2026.08.26 目录级谓词（自 HarnessAgent BackupStore 平移）：目录级剪枝专用，
    //   目录路径只查跳过目录段，不套文件扩展名白名单——文件级谓词对目录名（多无
    //   扩展名）会误杀整棵子树。未注入时退回 m_pfFilter。
    std::function<bool(const QString&)> m_pfDirFilter;
    // 2026.08.26 单文件大小上限（字节，自 HarnessAgent 平移）：超限文件不入库（不报错）；
    //   0 = 不限。
    qint64 m_iMaxFileBytes = 0;

    // 2026.08.29 可中止备份（修「窗口关闭后进程僵死」）：大工程（含 node_modules 的
    //   pnpm 单仓，实测 5.6 万文件 25 分钟未扫完）首轮快照在后台线程跑时，应用退出/
    //   下一轮快照须能叫停——RequestAbort() 置位后扫描/哈希循环及时退出（Backup 返回
    //   0 静默失败）。复位只应由启动线程前的主线程做（ResetAbort），线程内不复位，
    //   防并发中止被吞。
    void RequestAbort() { m_bAbort.store(true); }
    void ResetAbort()  { m_bAbort.store(false); }
    std::atomic<bool> m_bAbort{false};

    // —— 版本操作 ——
    int  Backup(const QString& a_sKind, const QString& a_sOwner,
                const QString& a_sStage, const QString& a_sPrompt, int a_iTarget);   // →seq，0=失败
    bool Restore(int a_iSeq, QString& a_sErr);          // 原子恢复 + hash 校验
    QList<SBackupVersion> List(const QString& a_sOwner) const;   // 倒序（time ISO 降序）
    bool Diff(int a_iSeqOld, int a_iSeqNew, SDiffResult& a_stOut) const;
    // 2026.08.24 回退窗口「查看变更」：读指定版本中某文件的内容（定位 manifest →
    // 解压 blob 到内存）。文件不在该版本 manifest / 旧格式 / blob 损坏 → false + a_sErr。
    bool ReadFile(int a_iSeq, const QString& a_sRelPath, QByteArray& a_bufOut, QString& a_sErr) const;
    int  PurgeOwner(const QString& a_sOwner);           // 删 owner 全部版本+GC，返回释放 blob 数
    int  GcOrphanBlobs();                               // 无引用 blob 清理，返回删除数
    // 2026-10-08 GC 本体抽为静态路径版：Open 时后台节流 GC 只捕获备份根路径执行，
    //   不持 store/宿主指针（切工程销毁 store 不悬垂）。tmp 清理带 10 分钟新鲜度
    //   守卫（后台化后可能与在途备份并发，防误删正在写的 blob.tmp*）。
    static int GcOrphanBlobsAtPath(const QString& a_sRoot);
    // 2026.09.21 基准截断（用户需求：回退历史太多时选指定记录为基准、删更早的全部记录）：
    //   删除所有 seq < a_iBaseSeq 的 meta（基准本身保留=最老可回退点）+ 孤儿 blob GC。
    //   安全性依据：每版 manifest 全量自包含（path→hash 完整清单），删旧版不影响存活版
    //   可恢复性；唯一例外=同源引用版（v1.4.85 无差异 alias，仅 base 指针）——凡 base
    //   落在删除区间的先**物化**（基版 files 拷入该 meta、摘除 base 键，原子重写）再删。
    //   a_bDryRun=true 只统计不动盘（确认框预估用）。安全阀：notice.json 待恢复现场拒绝；
    //   GC 跳过 10 分钟内新写入的 blob（并发备份 blob 先落盘、meta 后提交的窗口保护）。
    //   2026.09.21 补 a_iDeletedBlobs：删除的内容块文件数（完成提示「删了多少文件」用）。
    bool TruncateBefore(int a_iBaseSeq, bool a_bDryRun,
                        int& a_iDeletedVersions, int& a_iDeletedBlobs,
                        qint64& a_iFreedBytes, QString& a_sErr);
    bool HasRestoreTmp() const;                         // _restore_tmp 残留探测
    bool DiscardRestoreTmp(QString& a_sErr);            // 丢弃残留现场（删 _restore_tmp，自 HarnessAgent 平移）
    bool RestoreFromTmp(QString& a_sErr);               // 残留现场还原（_restore_tmp 拷回源码根）

    // —— 回退告知标志（notice.json）——
    bool LoadPendingNotice(int& a_iTargetSeq, QString& a_sOwner) const;
    void SetPendingNotice(int a_iTargetSeq, const QString& a_sOwner);
    void ClearPendingNotice();

    // —— 回填（summary 等扩展字段按 key 写入 meta 顶层）——
    bool SetMetaField(int a_iSeq, const QString& a_sKey, const QJsonValue& a_vValue);

private:
    QString m_sBackupsRoot;
    QString m_sSourceRoot;
    bool    m_bBom;
};
// ===== [/PortableCore] =====

// 工程管理：负责工程根目录、.autodev 目录结构、guide.md / record.md 的维护，
// 以及任务私有产物目录的创建。guide.md 缺失时通过 claude 扫描生成。
class CProjectManager : public QObject {
    Q_OBJECT

public:
    explicit CProjectManager(QObject* a_pParent = nullptr);
    ~CProjectManager() override;

    // 设置工程根目录（绝对路径）
    bool Open(const QString& a_sDir);
    QString ProjectDir() const { return m_sProjectDir; }

    // 确保 .autodev 与 .autodev/tasks 存在
    bool EnsureAutoDev();

    // —— 任务级配置覆盖（2026.09.09 v2.1.143）——
    // 设置参数（功能→设置 所管理的运行参数键）支持按任务覆盖：任务选中时，设置页
    //   读=任务档键优先（激活时自动合并回填全局缺键，全局后续新改动也在再次选中时
    //   流入）、写=落任务档 <工程>/.autodev/tasks/<id>/config.ini；未选任务/空 id 时
    //   读写全局 config.ini（原行为）。界面态键（[Recent]/[UI]/[Window]/[Layout]/
    //   [SettingsWindow]）不参与覆盖恒走全局。任务档随任务目录走（在席锁保护面内）。
    void SetTaskConfigOverlay(const QString& a_sTaskId);   // 空 id=清除覆盖
    bool TaskConfigOverlayActive() const { return !m_sTaskCfgFile.isEmpty(); }
    QString TaskConfigFile() const { return m_sTaskCfgFile; }
    // 设置类 Load*/Save* 实际生效的 config 路径（覆盖激活=任务档，否则全局）。
    QString SettingsCfgPath() const;

    // .autodev/guide.md 是否存在
    bool HasGuide() const;

    // <root>/.autodev
    QString AutoDevDir() const;
    // <root>/.autodev/tasks/<id>
    QString TaskDir(const QString& a_sTaskId) const;
    // 创建任务私有目录
    bool InitTaskDir(const QString& a_sTaskId);

    // 扫描 .autodev/tasks/*/task.json，加载全部历史任务（返回对象无父，调用方接管生命周期）
    QList<CTaskInfo*> LoadAllTasks() const;

    // 读 guide.md 全文（不存在返回空）
    QString ReadGuide() const;
    // 向 .autodev/record.md 追加一行（自动加换行）
    bool AppendRecord(const QString& a_sLine);
    // 向 .autodev/tasks/<id>/run.log 追加一行（首次创建写 UTF-8 BOM，之后纯追加）。
    // 每个任务的完整运行流水（system/assistant/tool/event）落此，便于事后复盘改进。
    bool AppendTaskLog(const QString& a_sTaskId, const QString& a_sLine);

    // —— 对话流持久化文件（#1 助手 / #6 任务）——
    // 助手会话：.autodev/assistant.json（sid + 撤销栈 + 对话块）
    QString AssistantStateFile() const;
    bool WriteAssistantState(const QByteArray& a_sData) const;
    QByteArray ReadAssistantState() const;
    // 任务对话流：.autodev/tasks/<id>/chat.json（仅对话块，便于打开工程恢复日志区）
    QString TaskChatFile(const QString& a_sTaskId) const;
    bool WriteTaskChat(const QString& a_sTaskId, const QByteArray& a_sData) const;
    QByteArray ReadTaskChat(const QString& a_sTaskId) const;
    // 每任务助手存档：.autodev/tasks/<id>/assistant.json（sid + 撤销栈 + guideHash + 对话块 + ctxFill）。
    //   结构与工程级 assistant.json 完全一致；选中任务时助手状态存这里（跟着任务走），无任务回退工程级。
    QString TaskAssistantFile(const QString& a_sTaskId) const;
    bool WriteTaskAssistantState(const QString& a_sTaskId, const QByteArray& a_sData) const;
    QByteArray ReadTaskAssistantState(const QString& a_sTaskId) const;
    // —— 分档存储（2026-11-26 架构级根治「整档蒸发」）——
    //   单文件全量覆盖下任何坏写都同时作用于全部助手（四次事故的共性根源）。分档后
    //   每助手独立文件：坏一个只损一个，聚合镜像 assistant.json 仅作兼容只读。
    //   全局  <工程>/.autodev/assistants/<asstId>.json   （正本，每助手一档）
    //         <工程>/.autodev/assistants/_removed/       （删除/回退留底，删除可逆）
    //         <工程>/.autodev/assistant.meta.json        （active/backend，小文件）
    //   任务  .autodev/tasks/<id>/assistants/...           （同构）
    QString AsstSplitDir(bool a_bTask, const QString& a_sTaskId) const;
    QByteArray ReadAsstStateAggregated(bool a_bTask, const QString& a_sTaskId) const;
    bool WriteAsstStateAggregated(bool a_bTask, const QString& a_sTaskId,
                                  const QByteArray& a_sData) const;
    // 每任务经验记忆：.autodev/tasks/<id>/memory.md（任务各阶段/助手沉淀的经验，agent 自治维护，
    //   本层只读；写入由 prompt 中的追加规则驱动 agent 用 Edit 完成，任务目录已由 InitTaskDir 保证）。
    QString TaskMemoryFile(const QString& a_sTaskId) const;
    QString ReadTaskMemory(const QString& a_sTaskId) const;

    // 异步生成 guide.md：扫描工程结构调 claude
    void BuildGuideAsync();
    // 2026.08.18 guide 生成/同步 runner 任一运行中（后端切换保护与漂移重建判定用）。
    bool IsGuideBusy() const;

    // 需求4：按任务变更清单（changed_files.md）用独立 agent 增量更新 guide.md。
    //   a_sTaskId 非空 → 用该任务的 changed_files.md；空 → 取最新一份（手动触发）。
    //   无 guide / 无清单 / 上一次同步仍在跑 → 发 sigGuideSyncFinished(false,…) 并返回。
    void SyncGuideAsync(const QString& a_sTaskId);

    // 任务启动前增量同步 guide.md 的文件指纹表（FR1.2/FR1.3/FR1.4）：
    //   Scan 当前工程 → 读 guide → 解析既有指纹表 → Diff 出增/改/删 → 有变化才增量回写。
    //   全程吞错，失败不抛、不阻断任务启动（guide 缺失 / 无指纹段 / IO 错误 → 安全 return）。
    //   无变化时 guide.md 字节不变（FR1.4）。
    void SyncGuideIncremental();

    // 读 guide.md → 解析指纹表（供测试 / 外部观察）。guide 缺失 / 无指纹段 → 返回空表。
    QList<SFileFingerprint> ReadFingerprintTable() const;

    // ---- 最近打开工程历史（MRU）----
    // 记录一条最近打开的工程路径：规范化 → 去重 → 置顶（MRU）→ 持久化。
    // 成功打开工程后由 CMainWindow 调用。
    void AddRecent(const QString& a_sDir);
    // 2026.08.20 从 MRU 移除一条（最近打开对话框右键删除；不存在则 no-op）并落盘。
    void RemoveRecent(const QString& a_sDir);
    // 当前 MRU 历史列表（内存，最前 = 最近打开）。
    QStringList RecentProjects() const;
    // 2026.09.20 打开次数统计（与 RecentProjects 同序同长；旧档无计数键 → 1）：
    //   AddRecent 每次命中累加，用于观察各工程的使用/修改频率。
    QList<int> RecentOpenCounts() const { return m_aiRecentOpens; }
    // 从 exe 同级 config.ini 载入历史到内存（程序启动时调一次）。
    void LoadRecent();
    // 清空历史（本期 UI 不暴露，预留）。
    void ClearRecent();

    // ---- 目录选择记忆（exe 同级 config.ini 的 [UI] LastProjectDir）----
    // 2026.08.20 新建/打开工程的目录对话框初始定位：上次选择过的目录；无记录/目录已
    //   不存在时返回空串（调用方回退 exe 目录）。落盘失败不抛。
    QString LastBrowseDir() const;
    void SetLastBrowseDir(const QString& a_sDir);

    // ---- 主窗口几何持久化（exe 同级 config.ini 的 [Window] 段）----
    // 保存窗口位置/大小/最大化态；落盘失败不抛、不退出（与 SaveRecent 一致）。
    bool SaveWindowGeometry(const QRect& a_stGeometry, bool a_bMaximized);
    // 载入窗口几何；无 config.ini / 缺键时返回 false（调用方用默认几何）。
    bool LoadWindowGeometry(QRect& a_stGeometry, bool& a_bMaximized);

    // ---- 多实例工程锁（2026.09.07 v2.1.123）----
    // <工程>/.autodev/instance.lock：在席实例标记。工程态（assistant.json/task.json/
    //   guide/record）为整文件后写覆盖先写，双实例同开一工程会互踩——OpenProjectDir
    //   打开前查锁（他实例持有：弹阻断确认，默认 No），打开成功写自己的锁、切走/退出
    //   时摘除；崩溃/重启残留锁自动失效接管。
    // 2026-10-17 v4.4.387 根治层：在席生死不再靠 PID 启发式猜测——项目打开期间本
    //   实例持有命名内核对象（Event）Global\AutoCodeSeat_v1_<sha256(path)>；进程无论
    //   正常退出/崩溃/被杀/机器重启/断电，句柄随进程消亡信号自动消失，永不残留、
    //   PID 复用/权限盲区全部免疫。IsProjectHeldByOther 优先探测该信号；无信号
    //   （对端为未升级旧版实例）回退 PID 判活（混版本双开仍拦，勿删回退分支）。
    struct SProjectLock {
        qint64  iPid = 0;
        QString sExe;
        QString sStarted;
        // 2026-10-17 持锁进程创建时刻（Unix epoch ms，GetProcessTimes；started 是写锁
        //   时刻仅供展示，不可用于身份比对）。>0 时与实际进程创建时刻交叉验证（±3s），
        //   不一致 = 同名 AutoCode 进程复用 PID → 陈旧锁；旧档无此字段则跳过（兼容）。
        qint64  iProcStartMs = 0;
    };
    static QString ProjectLockPath(const QString& a_sProjectDir);
    // 读锁（存在且带 pid 才 true）；a_pOut 可空。
    static bool ReadProjectLock(const QString& a_sProjectDir, SProjectLock* a_pOut = nullptr);
    // 锁主进程存活且非本进程（含进程名复核；OpenProcess 拒绝访问（LocalSystem
    //   svchost 等受保护进程恒如此）时经 Toolhelp32 快照复核进程名，非 AutoCode*
    //   判陈旧——2026-10-17 修：重启残留锁 PID 被系统服务复用 + 旧版"保守当活"
    //   曾误报「工程已被其他实例打开」；锁带 procStartMs 时再交叉验证创建时刻，
    //   同名 AutoCode 进程复用 PID 亦识别）。
    static bool IsLockHolderAlive(const SProjectLock& a_stLock);
    // Toolhelp32 快照按 PID 查进程映像名（枚举无需打开目标进程，受保护进程名亦
    //   可见）；返回是否在快照中找到，a_pOutName 可空。供锁复核/测试用。
    static bool SnapshotImageNameOfPid(qint64 a_iPid, QString* a_pOutName = nullptr);

    // —— 在席信号（内核对象层，2026-10-17 v4.4.387；详见上面锁节注释）——
    // 工程在席信号的命名内核对象名（Global\AutoCodeSeat_v1_<sha256 前 24 hex>；
    //   空目录返回空串）。
    static QString ProjectSeatEventName(const QString& a_sProjectDir);
    // 信号是否存在 = 某活实例持有该工程（跨会话/跨用户 Global 命名空间；进程消亡
    //   即消失。探测失败且非“不存在”时保守视为在席——宁可误报可确认，不可漏报互踩）。
    static bool ProbeProjectSeatEvent(const QString& a_sProjectDir);
    // 本实例取得并持有在席信号（他实例已持/信号层不可用返回 false，不抛不计；
    //   调用方降级文件锁口径继续，勿用作阻断条件）。
    bool HoldProjectSeatEvent(const QString& a_sProjectDir);
    // 释放本实例持有的在席信号（切工程/退出；句柄不可继承，子进程不会续命）。
    void DropProjectSeatEvent();
    static void WriteProjectLock(const QString& a_sProjectDir);
    // 仅摘 pid==本进程 的锁（他实例/陈旧锁不动）。
    static void ReleaseProjectLock(const QString& a_sProjectDir);
    // 便捷判定：锁存在、锁主活、且非本进程 → true（a_pDesc 带展示描述）。
    static bool IsProjectHeldByOther(const QString& a_sProjectDir, QString* a_pDesc = nullptr);

    // ---- 设置对话框几何持久化（[SettingsWindow] 段 X/Y/W/H）----
    // 2026.08.27：设置窗口大小/位置跨会话记忆（与主窗口 [Window] 同口径，无最大化态）。
    bool SaveSettingsDialogGeometry(const QRect& a_stGeometry);
    bool LoadSettingsDialogGeometry(QRect& a_stGeometry);

    // ---- FR-4 界面布局持久化：主 QSplitter 比例（exe 同级 config.ini 的 [Layout] 段）----
    // 保存 QSplitter::saveState() 的字节数组（以 Base64 文本落盘）；失败不抛、不退出。
    bool SaveSplitterState(const QByteArray& a_stState);
    // 载入 splitter 状态；无 config.ini / 缺键 → 返回空（调用方判空跳过 restoreState）。
    QByteArray LoadSplitterState();

    // ---- 2026.08.18 任务列表高度持久化：左栏垂直 QSplitter（[Layout] VSplit）----
    // 任务列表/资源管理器之间的拖动分隔条位置，语义与主 Splitter 对完全一致（Base64 文本）。
    bool SaveVSplitState(const QByteArray& a_stState);
    // 2026.08.29 主界面布局碎片通用键值（[Layout] 节）：历史任务列宽/左栏 Tab 页/
    //   阶段产物分割条/查看变更窗口几何等小项，调用方自定义格式（整型串或 base64）。
    bool SaveLayoutValue(const QString& a_sKey, const QString& a_sVal);
    QString LoadLayoutValue(const QString& a_sKey) const;
    QByteArray LoadVSplitState();

    // ---- FR-4 助手 autocompact：2026.08.15 起改为「比例制」（[Adhoc] AutoCompactPct）----
    // 旧 [Adhoc] AutoCompact（千 token 绝对阈值）已废弃删除。比例为上下文窗口的百分比
    // （10..95），编排器按「窗口 × 比例」换算成 --autocompact <n>k。
    // 落盘失败不抛；Load 无记录/非法值返回 75（默认）。
    bool SaveAutoCompactPct(int a_iPct);
    int  LoadAutoCompactPct() const;
    // 比例制换算：K（千 token）= 窗口 × 比例 ÷ 100 ÷ 1000。窗口按模型探测
    // （2026-10-15 [Adhoc] ContextLimit 用户覆盖已删，探测为唯一来源；
    // guide 同步等内置 runner 调 claude 时用）。
    int AutoCompactKFor(const QString& a_sModel) const;
    // 评审阶段并行视角数（[Review] Parallel）：1=串行回退；>1=多视角并行（默认 3）。
    // 无 config.ini/缺键 → 默认 3；非法值（<1 或 >8）兜底回 3。
    bool SaveReviewParallel(int a_iN);
    int  LoadReviewParallel();

    // ---- 阶段联网检索开关（config.ini 的 [Agent] WebSearch）----
    // 2026.08.15：控制各阶段 Claude 是否可用 WebSearch/WebFetch 联网收集信息。
    // 1=允许（默认）；0=全阶段禁用（编排器在 --disallowedTools 追加 WebSearch,WebFetch）。
    // 离线/内网环境改 0 即可，每个阶段启动时读取生效。
    bool SaveWebSearch(bool a_bOn);
    bool LoadWebSearch();
    // 2026-10-08 Claude Code 后端跟随共享大模型表（[Agent] ClaudeFollowShared，默认 0）：
    //   1 = claude 任务/助手全走共享表当前条目（env 注入，需 anthropic 兼容端点）。
    bool LoadClaudeFollowShared() const;
    bool SaveClaudeFollowShared(bool a_bOn);
    // 2026-10-08 Claude 专属参数（[Agent] Claude*，设置→Claude Code 页）：
    //   MaxThinkTok=思考预算 MAX_THINKING_TOKENS（0=不注入走默认）；
    //   SmallModel=小模型映射 ANTHROPIC_SMALL_FAST_MODEL（空=不注入，后台小任务
    //   走 claude 自身配置——中转网关需同时提供该小模型名，可在此映射为条目名）。
    bool SaveClaudeMaxThinkTok(int a_iTok);
    int LoadClaudeMaxThinkTok() const;
    bool SaveClaudeSmallModel(const QString& a_sModel);
    QString LoadClaudeSmallModel() const;
    // 2026-10-08 全后端共用 node 路径（[Agent] NodePath；空=走 PATH；兼容读取旧
    //   DshNode/PiNode/CodexNode/HermesNode 专用键——缺共享键时取首个非空旧键并回写）。
    bool SaveNodePath(const QString& a_sPath);
    QString LoadNodePathShared();

    // ---- 运行策略（config.ini 的 [Policy] 段，设置对话框可改）----
    // 单阶段最大迭代次数（驳回重跑熔断阈值，默认 3；合法 1..9）。
    bool SaveMaxIter(int a_iN);
    int  LoadMaxIter();
    // 2026.09.22 评审驳回迭代熔断升级时弹人工介入窗（放行/再迭代/保持暂停）；缺省开，置 0 回旧静默口径。
    bool LoadReviewAskOnEscalate();
    // 驳回后单阶段最大续跑次数（默认 3；合法 1..9）。
    bool SaveMaxResume(int a_iN);
    int  LoadMaxResume();
    // 评审阶段驳回后最大续跑次数（默认 1；合法 1..9）。
    bool SaveReviewResume(int a_iN);
    int  LoadReviewResume();

    // ---- 代码审查引擎（config.ini 的 [Review] 段，2026-09-30 ReviewSdk 接入）----
    // 任务 CodeReview 阶段静态预审开关（SdkOnStage，缺省开；关=回到纯 agent 评审）。
    bool LoadReviewSdkOnStage();
    // 单轮送审文件上限（SdkMaxFiles，缺省 12；防大改动任务预审耗时失控）。
    int  LoadReviewSdkMaxFiles();
    // 单文件 LLM 调用超时秒（SdkTimeoutSec，缺省 600；合法 60..3600）。
    int  LoadReviewSdkTimeoutSec();

    // ---- Agent 运行参数（config.ini 的 [Agent] 段，设置对话框可改）----
    // claude 命令（默认 "claude"；可用绝对路径指向指定安装）。
    bool    SaveClaudeCmd(const QString& a_sCmd);
    QString LoadClaudeCmd();
    // ask_user 提问等待超时秒数（默认 600；合法 30..86400，经 mcp-config env 传给 AskServer 子进程）。
    bool SaveAskTimeoutSec(int a_iSec);
    int  LoadAskTimeoutSec();
    // 2026.08.17 停滞检测阈值分钟数（[Agent] StallMinutes，默认 10；合法 1..120）：
    //   claude 进程活着但持续零输出达到阈值 → 判挂起，kill 后按会话断点自动续跑。
    int  LoadStallMinutes();

    // ---- 2026.08.18 Agent 后端与 DeepSeekHarness 参数（[Agent] 段，全局单选）----
    // 后端：claude=1（默认）/ dsh=2（DeepSeekHarness JSON-RPC）/ pi=3（PIAgent NDJSON 流式）。
    bool SaveAgentBackend(int a_iBackend);
    int  LoadAgentBackend();
    // 2026-11-13 LLM 代理（[Agent] ProxyMode/ProxyHost/ProxyPort）：0=不启动（缺省）/
    //   1=使用系统代理/2=自定义；模型条目勾「使用代理」时经其发请求（详见 .cpp）。
    bool SaveProxyConfig(int a_iMode, const QString& a_sHost, int a_iPort);
    int  LoadProxyMode() const;
    QString LoadProxyHost() const;
    int  LoadProxyPort() const;   // 1..65535，非法/缺省 0
    // 2026.08.18 轻量自动配置：DSH 仓库根目录（deepseek-harness 目录；bin.js/cordis.yml 按
    //   固定布局由此推导；空=启动时探测 exe 同级 DeepSeekHarness 目录）。
    bool    SaveDshRoot(const QString& a_sRoot);
    QString LoadDshRoot();
    // 2026.09.27 DSH 额外可写目录（[Dsh] ExtraWriteDirs；';' 分隔）：pwsh 沙箱的写
    //   强制是纯 NTFS DACL，对额外目录授工作区写 SID 的 ACE 即放行（见
    //   CDeepSeekRunner::ApplyExtraWriteDirs）；典型=插件工程的关联项目产物目录。
    bool    SaveDshExtraWriteDirs(const QStringList& a_aDirs);
    QStringList LoadDshExtraWriteDirs();
    // DSH 三路径（node.exe / bin.js / cordis.yml；空=未配置/按根目录推导，StartStage 前置校验报失败）。
    bool    SaveDshNodePath(const QString& a_sPath);
    QString LoadDshNodePath();
    bool    SaveDshBinJsPath(const QString& a_sPath);
    QString LoadDshBinJsPath();
    bool    SaveDshCordisPath(const QString& a_sPath);
    QString LoadDshCordisPath();
    // DSH provider/model（默认 glm-custom / glm-5.2，内网中继 anthropic-messages API）。
    bool    SaveDshProvider(const QString& a_sProvider);
    QString LoadDshProvider();
    // 2026-10-19 DSH 会话权限模式（[Agent] DshPermissionMode；缺省
    //   danger-full-access，与 Codex/claude 后端 unrestricted 姿态对齐）。
    bool    SaveDshPermissionMode(const QString& a_sMode);
    QString LoadDshPermissionMode();
    bool    SaveDshModel(const QString& a_sModel);
    QString LoadDshModel();
    // 2026.08.18 DSH 计费单价（$/百万 token）：DSH 只报 token，客户端按单价折算；
    //   默认对齐 claude 后端 Sonnet 档价目（同网关口径）。
    bool    SaveDshPriceInPerM(double a_d);
    double  LoadDshPriceInPerM();
    bool    SaveDshPriceCacheReadPerM(double a_d);
    double  LoadDshPriceCacheReadPerM();
    bool    SaveDshPriceCacheWritePerM(double a_d);
    double  LoadDshPriceCacheWritePerM();
    bool    SaveDshPriceOutPerM(double a_d);
    double  LoadDshPriceOutPerM();
    // 2026.08.20 PIAgent 计费单价（$/百万 token，[Agent] PiPrice*PerM）：同 DSH 口径。
    bool    SavePiPriceInPerM(double a_d);
    double  LoadPiPriceInPerM();
    bool    SavePiPriceCacheReadPerM(double a_d);
    double  LoadPiPriceCacheReadPerM();
    bool    SavePiPriceCacheWritePerM(double a_d);
    double  LoadPiPriceCacheWritePerM();
    bool    SavePiPriceOutPerM(double a_d);
    double  LoadPiPriceOutPerM();
    // 2026.08.18 自定义大模型表（[DshModels] Count/Active/M<i>*）。
    //   a_pActive 带出激活下标（-1 = 无；表空即未启用该功能）。
    QList<SDshModelEntry> LoadDshModels(int* a_pActive = nullptr);
    bool    SaveDshModels(const QList<SDshModelEntry>& a_aModels, int a_iActive);
    // 2026.10.11 全局作用域读激活下标（无视任务档覆盖）：设置保存时对比「刚存的激活项」
    //   与全局现值——选中任务保存只写任务档且全局 Active 保持原值，用户取消选择/重启
    //   后助手回退全局旧模型却无感知（实害："改了当前模型没生效"）。返回 -1 = 表空。
    int LoadModelsActiveGlobal(const wchar_t* a_pSect) const;

    // ---- PIAgent 第三后端（2026.08.19，[Agent] Pi* 键；空=未配置/默认）----
    //   root = PIAgent 仓库根（其下 pi\ 为 monorepo；空=启动时探测 exe 同级 PIAgent）；
    //   node 空=走 PATH；provider 默认 anthropic；model 空=用 pi 默认；thinking 空=默认。
    bool    SavePiRoot(const QString& a_sRoot);
    QString LoadPiRoot();
    bool    SavePiNodePath(const QString& a_sPath);
    QString LoadPiNodePath();
    bool    SavePiProvider(const QString& a_sProvider);
    QString LoadPiProvider();
    bool    SavePiModel(const QString& a_sModel);
    QString LoadPiModel();
    // API key 明文存 config.ini（与 DSH SCustomModel 同口径，设置页 tooltip 告知）。
    bool    SavePiApiKey(const QString& a_sKey);
    QString LoadPiApiKey();
    // thinking 级别（off/minimal/low/medium/high/xhigh/max；空=默认）。
    bool    SavePiThinking(const QString& a_sLevel);
    QString LoadPiThinking();
    // 2026-10-08 思考强度（各 harness 参数页）：空=默认不注入。
    //   DshEffort=DSH initialize reasoningEffort（off/low/high/max）；
    //   CodexEffort=-c model_reasoning_effort（minimal/low/medium/high/xhigh）；
    //   HermesEffort=config.yaml agent.reasoning_effort（false/minimal..ultra）。
    bool    SaveDshEffort(const QString& a_sLevel);
    QString LoadDshEffort();
    bool    SaveCodexEffort(const QString& a_sLevel);
    QString LoadCodexEffort();
    bool    SaveHermesEffort(const QString& a_sLevel);
    QString LoadHermesEffort();
    // 2026.08.20 PiAgent 自定义大模型表（[PiModels] Count/Active/M<i>*，口径同
    //   [DshModels]）：激活条目经 ~/.pi/agent/models.json 生效（CPiAgentRunner 合成写）。
    QList<SDshModelEntry> LoadPiModels(int* a_pActive = nullptr);
    bool    SavePiModels(const QList<SDshModelEntry>& a_aModels, int a_iActive);
    // ---- CodexHarness 第四后端（OpenAI Codex CLI 0.87.0，[Agent] Codex* 键）----
    //   Root=npm 工程根（Execute\CodexHarness）；Node=node.exe（空=PATH）；Provider
    //   空=autocode（~/.codex/config.toml 槽位）；WireApi 默认 chat（v0.88+ 仅 responses）。
    bool    SaveCodexRoot(const QString& a_sRoot);
    QString LoadCodexRoot();
    bool    SaveCodexNodePath(const QString& a_sPath);
    QString LoadCodexNodePath();
    bool    SaveCodexProvider(const QString& a_sProvider);
    QString LoadCodexProvider();
    bool    SaveCodexModel(const QString& a_sModel);
    QString LoadCodexModel();
    bool    SaveCodexApiKey(const QString& a_sKey);
    QString LoadCodexApiKey();
    bool    SaveCodexBaseUrl(const QString& a_sUrl);
    QString LoadCodexBaseUrl();
    bool    SaveCodexWireApi(const QString& a_sApi);
    QString LoadCodexWireApi();
    // 2026.08.21 Codex 自定义大模型表（[CodexModels]）：激活条目覆盖 Provider/模型/
    //   BaseUrl/WireApi/APIKey 固定路由，经 ~/.codex/config.toml 的 autocode-<n>
    //   provider 槽位生效（CCodexRunner 合成写）；口径同 [PiModels]。
    QList<SDshModelEntry> LoadCodexModels(int* a_pActive = nullptr);
    bool    SaveCodexModels(const QList<SDshModelEntry>& a_aModels, int a_iActive);

    // ---- Hermes 第五后端（任务 3213cdbf，[Agent] Hermes* 键）----
    //   Root=Harness 根（探测序 HermesRoot → exe 同级 HermesHarness → npm 全局）；
    //   Node=node.exe（空=PATH）；Model/ApiKey/BaseUrl 走网关（OpenAI/Anthropic 兼容）。
    bool    SaveHermesRoot(const QString& a_sRoot);
    QString LoadHermesRoot();
    bool    SaveHermesNodePath(const QString& a_sPath);
    QString LoadHermesNodePath();
    bool    SaveHermesModel(const QString& a_sModel);
    QString LoadHermesModel();
    bool    SaveHermesApiKey(const QString& a_sKey);
    QString LoadHermesApiKey();
    bool    SaveHermesBaseUrl(const QString& a_sUrl);
    QString LoadHermesBaseUrl();
    // Hermes 计费单价（$/百万 token，口径同 Pi）。
    bool    SaveHermesPriceInPerM(double a_d);
    double  LoadHermesPriceInPerM();
    bool    SaveHermesPriceCacheReadPerM(double a_d);
    double  LoadHermesPriceCacheReadPerM();
    bool    SaveHermesPriceCacheWritePerM(double a_d);
    double  LoadHermesPriceCacheWritePerM();
    bool    SaveHermesPriceOutPerM(double a_d);
    double  LoadHermesPriceOutPerM();
    // Hermes 自定义大模型表（[HermesModels]；口径同 [PiModels]，条目复用 SDshModelEntry）。
    QList<SDshModelEntry> LoadHermesModels(int* a_pActive = nullptr);
    bool    SaveHermesModels(const QList<SDshModelEntry>& a_aModels, int a_iActive);

    // ---- 扫描排除目录（config.ini 的 [Scan] ExcludeDirs，逗号分隔）----
    // 空 = 用内置默认清单（.autodev/build/Execute/.git/.vs/node_modules/doc）。
    bool    SaveScanExcludeDirs(const QString& a_sDirs);
    QString LoadScanExcludeDirs();

    // ---- 备份排除目录（config.ini 的 [Backup] ExcludeDirs，逗号分隔）----
    // 空 = 用内置默认清单（.autodev/build/Execute/.git/.vs/x64）。
    bool    SaveBackupExcludeDirs(const QString& a_sDirs);
    QString LoadBackupExcludeDirs() const;

    // ---- 查找排除目录（config.ini 的 [Find] ExcludeDirs，逗号分隔；2026-11-07
    //      编辑→查找/替换的目录黑名单）----
    // 缺键 = 内置默认（.autodev/.git/.svn/.hg/.vs/node_modules/build/x64/Execute/
    //   TestSandbox/__pycache__/target）；界面态性质——读全局 ConfigFilePath
    //   （不随任务档覆盖，同 [Explorer] HiddenDirs 口径）。
    bool    SaveFindExcludeDirs(const QString& a_sDirs);
    QString LoadFindExcludeDirs() const;
    // 内置默认清单（缺键时的生效值；设置页预填用）。
    static QString DefaultFindExcludeDirs();

    // ---- 查找对话框界面态（[Find] Scope/CaseSensitive/WholeWord/Regex +
    //      HistoryCount/History0..N；2026-11-07 需求：选项持久化 + 查找历史）----
    struct SFindUiState {
        int m_iScope = 0;        // 0=全部（含关联项目） 1=本项目 2=任务和助手日志
                                 // 3=关联项目（仅关联根，2026-11-07 同日四改追加）
        bool m_bCase = false;    // 区分大小写
        bool m_bWord = false;    // 全字匹配
        bool m_bRegex = false;   // 使用正则表达式
        QStringList m_aHistory;  // 最近查找内容（时间倒序，新在前，≤20）
    };
    bool SaveFindUiState(const SFindUiState& a_stState);
    SFindUiState LoadFindUiState() const;

    // 2026-11-07（同日四改）查找源码根解析（自 CMainWindow 挪入工程层，纯文件
    //   静态可单测）：0=工程根+explorer.json 关联根（去重、不存在目录跳过）；
    //   1=仅工程根；3=仅关联根（「关联项目」范围——无关联根返回空列表）；
    //   其余（含 2=日志范围不产生源码根）兜底仅工程根。
    static QStringList SearchRootsFor(const QString& a_sProjectDir, int a_iScope);

    // ---- 资源管理器显示隐藏目录（config.ini 的 [Explorer] HiddenDirs，逗号分隔）----
    // 2026.09.23：内置硬编码隐藏清单（build/.git/.vs/node_modules）配置化——显式
    //   配置整体覆盖内置默认（清空=全可见），缺键=内置默认。与备份排除/扫描排除
    //   互不相干（那两个管备份范围与指纹扫描，这个只管资源管理器树显不显示）。
    bool    SaveExplorerHiddenDirs(const QString& a_sDirs);
    QString LoadExplorerHiddenDirs() const;
    // 内置默认清单（缺键时的生效值；设置页预填用，与面板默认同源）。
    static QString DefaultExplorerHiddenDirs();

    // ---- 对话日志渲染引擎（config.ini 的 [View] Engine，2026-10-17 自绘三期）----
    // 双引擎灰度（doc/对话流视图自绘改造方案.md §9.2）：Legacy=CMessageView 卡片流
    //   （缺省）；ModelView=CChatModel+CChatListView 自绘链。界面态键——读全局
    //   config.ini 不随任务覆盖（同 [Explorer] 口径）；建视图时读取，已建页不
    //   重建（切设置后重开会话 Tab/重启生效，HarnessAgent v1.9.44 同语义）。
    //   值恒归一为 "Legacy"/"ModelView" 两串（缺键/非法值一律 Legacy）。
    bool    SaveViewEngine(const QString& a_sEngine);
    static QString LoadViewEngine();   // 静态（面板构造期无实例可读）
    static bool IsModelViewEngine(const QString& a_sEngine);   // "ModelView" 严格等值判定
    // 2026-10-31 源码预览语法高亮（[View] CodeSyntax，界面态键不随任务覆盖）：
    //   1=文件预览对 .c/.cpp/.h 等源码后缀用 CodeStyle 模块渲染（CodeParser.dll +
    //   CodeView.dll 动态加载，缺 DLL 自动回退纯文本）；0=恒纯文本。缺省 1。
    bool    SaveCodeSyntax(bool a_bOn);
    static bool LoadCodeSyntax();   // 静态（CFilePreviewWidget 无实例可调，ShowFile 现读）
    // 2026-10-17 全局 config.ini 路径静态版（ConfigFilePath 自此抽壳转发）。
    static QString GlobalConfigPath();

    // ---- 内置测试沙箱（2026-09-26，config.ini [Sandbox]，全局键不随任务覆盖）----
    // Enable 总开关（默认开）：Agent 后代 GUI 窗口自动幽灵化收纳 + sandbox_* 命令通道；
    // AutoGhost 自动收纳（默认开）；Record 自动录像（2026.10.02 起默认关，勾选后 MP4 存 exe\sandbox\rec）；
    // Fps 录制帧率 1..15（默认 5）；RetainDays 录像保留天数 1..365（默认 7，启动清理）。
    // Type 沙箱类型（2026-11-01 动态库化）：exe 同级 TestSandbox\<Type>.dll 的主干名，
    //   默认 GhostSandbox（内置幽灵沙箱）。
    bool SaveSandboxEnable(bool a_bOn);
    bool LoadSandboxEnable() const;
    bool SaveSandboxAutoGhost(bool a_bOn);
    bool LoadSandboxAutoGhost() const;
    bool SaveSandboxRecord(bool a_bOn);
    bool LoadSandboxRecord() const;
    bool SaveSandboxFps(int a_iFps);
    int  LoadSandboxFps() const;
    bool SaveSandboxRetainDays(int a_iDays);
    int  LoadSandboxRetainDays() const;
    bool SaveSandboxType(const QString& a_sType);
    QString LoadSandboxType() const;
    // 2026-11-02 双沙箱并行路由（[Sandbox] WindowEnable/VmEnable）：窗口槽
    //   (GhostSandbox) 与 VM 槽 (MsbSandbox) 同时可用、按命令自动路由——
    //   Windows GUI 测试走窗口沙箱，Linux 命令/不可信代码走 VM 沙箱。
    bool SaveSandboxWindowEnable(bool a_bOn);
    bool LoadSandboxWindowEnable() const;
    bool SaveSandboxVmEnable(bool a_bOn);
    bool LoadSandboxVmEnable() const;
    // 2026-11-02 物理输入拦截（[Sandbox] BlockSynth，默认开）：Agent 运行期吞掉
    //   合成鼠标/键盘事件——机制性根治 Agent 抢占用户鼠标键盘。
    bool SaveSandboxBlockSynth(bool a_bOn);
    bool LoadSandboxBlockSynth() const;

    // ---- 专家助手开关持久化（config.ini 的 [Adhoc] ExpertAssistant）----
    // 2026.08.26 闭环改造：启用后助手提交改码提示词时自动做编译/测试验证并回注重试；
    // 缺省关闭（0，2026.09.26 用户定稿）；1=手工启用（深度模式「规划→执行→验证」闭环）。
    //   LoadExpertAssistant 无记录返回 false。
    bool SaveExpertAssistant(bool a_bOn);
    bool LoadExpertAssistant() const;
    // 2026.09.26 专家助手深度链重启上限（[Adhoc] ExpertRestarts，默认 1；钳 0..5；
    //   0=不自动重启；实现已在 .cpp，此前缺头文件声明导致编译断——补齐）。
    int  LoadExpertRestarts() const;
    // 2026.09.23 助手单轮 --max-turns（默认 40，合法 10..200）——大重构触顶可放大。
    bool SaveAdhocMaxTurns(int a_iN);
    int  LoadAdhocMaxTurns() const;
    // 2026-10-08 提示词长度闸门（发送前估算 token，超限自动提炼）：
    //   PromptCtxPctMax=占当前模型上下文窗口百分比上限（默认 5，0=不限，1..50）；
    //   PromptTokMax=绝对 token 上限（默认 0=不限，两约束取更小者同时生效）。
    bool SaveAdhocPromptCtxPctMax(int a_iPct);
    int  LoadAdhocPromptCtxPctMax() const;
    bool SaveAdhocPromptTokMax(int a_iTok);
    int  LoadAdhocPromptTokMax() const;
    // 2026.09.23 v3.0.219 工作量评估开关（1=自动上调，0=恒用基值；缺省开）。
    bool SaveAdhocMaxTurnsAuto(bool a_bOn);
    bool LoadAdhocMaxTurnsAuto() const;

    // ---- FR-6 代码回退：源码备份 / 恢复 / 版本清单（纯本地 Qt 文件系统操作）----
    // 全量镜像工程源码到 .autodev/tasks/<id>/backups/<seq>/，返回版本序号（0=失败）。
    //   排除 .autodev/build/Execute/.git/.vs/x64 等（防递归，NFR-5）。首次备份不写 summary。
    int  BackupSources(const QString& a_sTaskId, const QString& a_sStage);
    // 回填某版本的修改内容摘要（阶段结束时调，FR-6.3：首次版本无摘要）。
    bool SetBackupSummary(const QString& a_sTaskId, int a_iSeq, const QString& a_sSummary);
    // 列出全部历史版本（按序号倒序，最新在前）。
    QList<SBackupVersion> ListBackups(const QString& a_sTaskId) const;
    // 原子恢复：把工程目录源码恢复为指定版本（临时目录中转，任一步失败回滚到恢复前状态）。
    //   a_sErr 回带错误信息；成功返回 true。二次确认由 UI 层负责。
    bool RestoreSources(const QString& a_sTaskId, int a_iSeq, QString& a_sErr);

    // ---- 统一增量备份库（CAS，doc/增量备份方案.md v3.1）：全部转发 CBackupStore ----
    // 统一库根 <工程>/.autodev/backups（store/ + NNNN.meta.json + notice.json）。
    QString UnifiedBackupsDir() const;
    int  BackupTree(const QString& a_sKind, const QString& a_sOwner,
                    const QString& a_sStage, const QString& a_sPrompt, int a_iTarget);
    // 原子恢复；legacy 版本（统一库无该 seq 时扫旧任务库）自动转调 RestoreSources。
    bool RestoreTree(int a_iSeq, QString& a_sErr);
    // 按版本条目分派（bLegacy → 旧库 RestoreSources；否则 CAS 恢复）——两库序号空间独立，
    // UI 选中条目时用此重载避免歧义。
    bool RestoreTree(const SBackupVersion& a_stVer, QString& a_sErr);
    // 统一库（过滤 owner）+ 旧全量库（owner 为任务 id 时）合并，按 time ISO 倒序。
    QList<SBackupVersion> ListUnifiedBackups(const QString& a_sOwner) const;
    bool DiffVersions(int a_iSeqOld, int a_iSeqNew, SDiffResult& a_stOut) const;
    // 2026.08.24 回退窗口「查看变更」：读统一库某版本中某文件内容（转发 CBackupStore::ReadFile；
    // 旧全量版本无 manifest，返回 false + 错误说明）。
    bool ReadUnifiedFile(int a_iSeq, const QString& a_sRelPath,
                         QByteArray& a_bufOut, QString& a_sErr) const;
    int  PurgeOwner(const QString& a_sOwner);
    int  GcOrphanBlobs();
    // 2026.09.21 基准截断：删 seq<基准 的全部统一库版本+孤儿 blob GC（转发 CBackupStore：
    //   TruncateBefore；存活引用版先物化）。dry-run 只预估不动盘。a_iDeletedBlobs=删除
    //   的内容块文件数。
    bool TruncateUnifiedBefore(int a_iBaseSeq, bool a_bDryRun,
                               int& a_iDeletedVersions, int& a_iDeletedBlobs,
                               qint64& a_iFreedBytes, QString& a_sErr);
    bool HasRestoreTmp() const;                 // _restore_tmp 残留探测（Open 尾/回退引擎前置）
    bool RestoreFromTmp(QString& a_sErr);       // 残留现场还原（拷回工程根）
    bool LoadPendingNotice(int& a_iTargetSeq, QString& a_sOwner) const;
    void SetPendingNotice(int a_iTargetSeq, const QString& a_sOwner);
    void ClearPendingNotice();
    bool SetUnifiedSummary(int a_iSeq, const QString& a_sSummary);   // = SetMetaField("summary")

signals:
    void sigGuideLog(const QString& a_sLine);
    void sigGuideFinished(bool a_bOk, const QString& a_sMsg);
    void sigGuideSyncFinished(bool a_bOk, const QString& a_sMsg);   // 需求4 guide.md 增量同步结果

private:
    // 2026-10-08 打开卡顿修复（.claude 巨型工程实害）：Open 尾的孤儿 blob GC 改后台节流
    //   ——旧版同步全量解析所有 meta.json（.claude/skills 12 万代码文件 → 每版 34MB ×
    //   44 版 = 1.5GB，实测 10-20s）卡 UI 线程。24h 节流（gc.stamp 打点）+ 线程池异步，
    //   仅捕获备份根路径（不持 this/store，切工程不悬垂）；进程级单飞标志防同根并发。
    void MaybeStartBackgroundGc();
    void OnGuideRunnerFinished(bool a_bOk, const QString& a_sResult,
                               qint64 a_iIn, qint64 a_iOut, double a_dCost, const QString& a_sSid);
    void OnGuideSyncRunnerFinished(bool a_bOk, const QString& a_sResult,
                                   qint64 a_iIn, qint64 a_iOut, double a_dCost, const QString& a_sSid);
    // 取 .autodev/tasks/*/changed_files.md 中 mtime 最新的那份路径（手动触发用）；无则空。
    QString FindLatestChangedFiles() const;
    // guide.md 增量同步水位线（.autodev/guide_sync.json）：已同步到的 record.md 行数。
    //   SyncGuideAsync 仅处理水位线之后的新增 record 行；BuildGuideAsync 全量重生成后重置为当前行数。
    QString GuideSyncFile() const;
    // 取 exe 同级 config.ini 全路径（GetModuleFileName 去文件名 + "config.ini"）。
    // 2026.08.20 转公开：主窗口 QFileSystemWatcher 盯此文件做多实例配置热重载。
public:
    QString ConfigFilePath() const;
    // 2026.08.29 备份中止窄接口（编排器析构/快照换班用；BackupStore() 本体保持私有）。
    void RequestBackupAbort();
    void ResetBackupAbort();
    // 2026-10-22 guide.md 篇幅约束四件套转公开（离线单测直达；纯字符串/json 助手，无副作用）。
    //   水位线 Load/Save 一并转公开：测试需要协同验证两键共存。
    QString GuideBodyText(const QString& a_sGuide) const;
    bool GuideOverBudget(const QString& a_sGuide) const;
    QString LoadGuideCompactHash() const;
    void SaveGuideCompactHash(const QString& a_sHash);
    int  LoadGuideSyncLines() const;
    void SaveGuideSyncLines(int a_iLines);
private:
    // FR-6：取任务备份根目录 .autodev/tasks/<id>/backups。
    QString BackupsDir(const QString& a_sTaskId) const;
    // 2026.09.09 v2.1.143 任务级配置覆盖：激活时把全局 config.ini 中覆盖节内、任务档
    //   缺失的键合并回填进任务档（只补缺、从不覆盖任务已有键）——设置类读序恒为
    //   「任务档键 → 全局键」且现有 Load* 单文件读法无需改动。
    void MergeFillTaskConfig();
    QString m_sTaskCfgFile;   // 任务级覆盖档路径（空=未激活）
    // 2026.09.09 v2.1.144 模型表列表级覆盖（用户需求：缺省配置恒保有最多模型）：
    //   ①读侧——任务档无本表（无 Count 键）时实时回退全局表（未显式保存过模型配置
    //   的任务跟随缺省超集；一旦任务态保存过即冻结为任务自己的表）；②写侧——任务
    //   态保存后 SyncModelTableToGlobal 把条目并入全局：同身份（URL+Api+ModelId，
    //   忽略大小写）更新内容、新身份追加、从不删除；全局 Active 保持，全局表空时
    //   采用任务表 Active（确保缺省配置自身可用）。
    QList<SDshModelEntry> LoadModelsFrom(const QString& a_sPath, const wchar_t* a_pSect,
                                         int* a_pActive) const;
    bool SaveModelsTo(const QString& a_sPath, const wchar_t* a_pSect,
                      const QList<SDshModelEntry>& a_aModels, int a_iActive);
    void SyncModelTableToGlobal(const wchar_t* a_pSect,
                                const QList<SDshModelEntry>& a_aModels, int a_iActive);
    // 模型表读路径：覆盖激活且任务档已有本表 → 任务档；否则全局（活回退，非键级）。
    QString TableCfgPath(const wchar_t* a_pSect) const;
    // 统一库 CBackupStore 惰性构造（m_sProjectDir 就绪后；线程安全，后台备份线程共用）。
    // 注入排除清单谓词（BackupExcludeDirs 顶层一级，含 .autodev 自身防递归）。
    CBackupStore* BackupStore() const;
    // FR-6（Q4 默认）：备份/恢复时排除的目录名清单（含 .autodev 自身，防递归无限增长，NFR-5）。
    // 2026.08.15：改读 config.ini [Backup] ExcludeDirs（逗号分隔；缺键回退内置默认），
    //   每次备份/恢复时现读，设置对话框保存后即生效。
    QStringList BackupExcludeDirs() const;
    // 路径规范化：cleanPath + 统一为正斜杠 + 去尾部分隔符（用于去重比较）。
    static QString NormalizePath(const QString& a_sDir);
    // 把 m_aRecentProjects 落盘到 config.ini（落盘失败不抛、不退出）。
    void SaveRecent();
    // 2026-10-31 v5.2.456 config.ini 编码自愈（LoadRecent 首调）：检出「UTF-8 化」的
    //   config（系统 Beta UTF-8 开关期间被 Windows profile API 按当轮 ACP 整文件重写
    //   的产物；特征=全文件 UTF-8 严格合法且含非 ASCII，GBK 中文档几乎不可能整段合法
    //   UTF-8）先备份再转回 GBK 重写——中文键值本次载入即已可读，且后续 Windows
    //   profile 写（ACP=936 常态）不再二次损坏。UTF-16 BOM 档/GBK 档/纯 ASCII 档不动。
    void SanitizeConfigEncoding();

    QString       m_sProjectDir;
    CAgentRunnerBase* m_pGuideRunner = nullptr;       // 2026.08.18 基类指针：后端经 CAgentRunnerFactory 全局单选
    CAgentRunnerBase* m_pGuideSyncRunner = nullptr;    // 需求4 guide.md 增量同步专用 runner
    // （2026.08.26 指纹同步后台线程占用标志已升为 SyncGuideIncremental 内进程级
    //   静态——detach 线程在对象析构后写成员=悬垂写，勿改回成员）

    QStringList   m_aRecentProjects;   // MRU，最前为最近
    QList<int>    m_aiRecentOpens;     // 2026.09.20 打开次数（与上表同序：AddRecent 命中累加/新条目=1）
    // 统一备份库（惰性构造；mutable：const 适配层方法内构造）。
    mutable CBackupStore* m_pBackupStore = nullptr;
    mutable QMutex  m_MutexStore;             // 惰性构造互斥（后台 stage 线程并发）
    void* m_hSeatEvent = nullptr;   // 2026-10-17 在席信号句柄（HANDLE 以 void* 存，避免头文件引 Windows.h；切工程/析构 Drop）
};
