// 内置测试沙箱管理器实现（说明见同名 .h）。
#include "CSandboxManager.h"
#include "CSandboxCore.h"
#include "CSandboxRecorder.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QThread>
#include <QCoreApplication>
#include <QPointer>
#include <atomic>
#include <vector>

// —— WinEvent 钩子线程：EVENT_OBJECT_SHOW 到达即把候选 HWND 投递回主线程 ——
// SetWinEventHook(OUTOFCONTEXT) 要求安装线程跑消息循环；钩子回调无用户参数，
// 用文件内静态指针路由到管理器（单实例；多 AutoCode 实例各持各的进程内指针）。
// 2026.09.28 改原子指针：主线程 Start/Shutdown 写、钩子线程 HookProc 读原本无同步，
//   管理器析构期间钩子线程可读到旧指针对销毁中的对象 invokeMethod（use-after-free 窗口）。
static std::atomic<CSandboxManager*> g_pSbxMgrForHook { nullptr };

// 2026-11-02 物理输入拦截生效位（钩子回调读，管理器写）：Agent 运行期启
//   （agent_active 命令置位 × cfg.bBlockSynth）。独立于 g_pSbxMgrForHook：回调
//   里只查本原子（relaxed），不经管理器对象（避免析构窗口悬垂）。
static std::atomic<bool>  g_bEatSynth   { false };
static std::atomic<qint64> g_iLastEatLog { 0 };   // 拦截日志节流（10s 一条）
static std::atomic<quint64> g_uEatCount  { 0 };   // 累计吞掉数（验证/诊断硬指标）

// 2026-11-02 Agent 运行态原子镜像（工作线程 agent_active 写、UI 线程收纳判定读）：
//   m_bAgentActive 普通成员跨线程读写是数据竞争，收纳兑底（IsTempArtifactPid）
//   需要无锁可读的真值，镜像一份（与 m_bAgentActive 同步维护；Shutdown 清零）。
static std::atomic<bool>  g_bSbxAgentActive { false };

// —— 2026-10-28 janitor/退出兑底击杀审计日志：exe 同级 sandbox\janitor_kills.log ——
// 每次真实击杀（或 AutoCode 自家镜像拦截）一行：时刻+杀手+目标+镜像+根+原因。
// 背景：v5.1.425 出生登记自登记漏洞导致主进程被自身 janitor 零痕迹击杀（多机实害），
// 修复后留审计口供回溯。写失败静默（审计不得反噬主流程）。
static void JanitorKillLog(DWORD a_dwTargetPid, const QString& a_sImg, DWORD a_dwRoot,
                           const QString& a_sWhy)
{
    const QString sDir = QCoreApplication::applicationDirPath() + QStringLiteral("/sandbox");
    QDir().mkpath(sDir);
    QFile fLog(sDir + QStringLiteral("/janitor_kills.log"));
    if (!fLog.open(QIODevice::WriteOnly | QIODevice::Append)) {
        return;
    }
    // 行尾已带 \r\n：禁再开 Text 模式（会把 \n 二次翻译成 \r\n → 实路 \r\r\n
    //   每行多出空行回车，审计日志逐行夹空行）。
    const QString sLine = QStringLiteral("[%1] killer_pid=%2 target_pid=%3 img=%4 root=%5 why=%6\r\n")
        .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")))
        .arg(QCoreApplication::applicationPid())
        .arg(a_dwTargetPid)
        .arg(a_sImg.isEmpty() ? QStringLiteral("?") : a_sImg)
        .arg(a_dwRoot)
        .arg(a_sWhy);
    fLog.write(sLine.toUtf8());
}

// 2026-11-20 收纳审计日志（与 janitor_kills.log 同目录同风格）：每笔窗口入册
//   （自动/代启动/续收纳/手动）记一行——收纳无声，用户看到窗口消失时可回溯
//   「收了谁、凭什么」；同名 exe 多实例（用户自开的 vs Agent 测试构建）靠
//   img 全路径 + pid 区分（MPlatform_QT.exe 三副本并存实测）。写失败静默
//   （审计不得反噬收纳主流程）。
static void GhostCaptureLog(DWORD a_dwPid, const QString& a_sImg, const QString& a_sTitle,
                            quintptr a_uHwnd, const QString& a_sWhy)
{
    const QString sDir = QCoreApplication::applicationDirPath() + QStringLiteral("/sandbox");
    QDir().mkpath(sDir);
    QFile fLog(sDir + QStringLiteral("/ghost_captures.log"));
    if (!fLog.open(QIODevice::WriteOnly | QIODevice::Append)) {
        return;
    }
    const QString sLine = QStringLiteral("[%1] pid=%2 hwnd=0x%3 img=%4 title=\"%5\" why=%6\r\n")
        .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")))
        .arg(a_dwPid)
        .arg(a_uHwnd, 0, 16)
        .arg(a_sImg.isEmpty() ? QStringLiteral("?") : a_sImg)
        .arg(a_sTitle)
        .arg(a_sWhy);
    fLog.write(sLine.toUtf8());
}

// 2026-11-20 收纳来源中文短名（对话框「来源」列与审计日志共用）。
QString CSandboxManager::GhostReasonText(int a_eReason)
{
    switch (a_eReason) {
        case kGhostTree:    return QStringLiteral("Agent进程树");
        case kGhostLaunch:  return QStringLiteral("沙箱代启动");
        case kGhostBorn:    return QStringLiteral("出生登记");
        case kGhostProject: return QStringLiteral("工程产物");
        case kGhostTemp:    return QStringLiteral("临时产物");
        case kGhostReadopt: return QStringLiteral("续收纳");
        case kGhostManual:  return QStringLiteral("手动");
        default:            return QStringLiteral("?");
    }
}

class CSbxHookThread : public QThread {
public:
    using QThread::QThread;
    std::atomic<DWORD> m_dwTid { 0 };

    void StopHook() {
        const DWORD dwT = m_dwTid.load();
        if (dwT != 0) {
            PostThreadMessageW(dwT, WM_QUIT, 0, 0);
        }
    }

protected:
    void run() override {
        // 2026.09.28 先强制建消息队列（PeekMessage PM_NOREMOVE）再发布 tid：否则
        //   StopHook 可能在队列创建前 PostThreadMessageW（投递失败丢 WM_QUIT，线程永不退出）。
        MSG stMsgPre;
        PeekMessageW(&stMsgPre, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
        m_dwTid = GetCurrentThreadId();
        HWINEVENTHOOK hHook = SetWinEventHook(
            EVENT_OBJECT_SHOW, EVENT_OBJECT_SHOW, nullptr, &CSbxHookThread::HookProc,
            0, 0, WINEVENT_OUTOFCONTEXT);
        // 2026-11-02 物理输入拦截：低级钩子与 WinEvent 同线程（均要求消息循环）。
        //   钩子常驻、回调只查原子标志（relaxed 读，极快）——生效/失效由
        //   管理器切 g_bEatSynth（避免动态装/卸钩子的窗口期与线程归属坑）。
        //   hMod 必须是「包含回调函数的模块」——本 dll（且回调是其静态成员）；
        //   传 nullptr 会取宿主 exe 模块，回调地址却在 dll 内 → 系统回调不到
        //   （实测静默失效，拦截不生效）。
        HMODULE hModSbx = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
                           | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&CSbxHookThread::MouseLLProc),
                           &hModSbx);
        HHOOK hMouseLL = SetWindowsHookExW(WH_MOUSE_LL, &CSbxHookThread::MouseLLProc,
                                           hModSbx, 0);
        HHOOK hKbdLL = SetWindowsHookExW(WH_KEYBOARD_LL, &CSbxHookThread::KbdLLProc,
                                         hModSbx, 0);
        MSG stMsg;
        while (GetMessageW(&stMsg, nullptr, 0, 0) > 0) {
            TranslateMessage(&stMsg);
            DispatchMessageW(&stMsg);
        }
        if (hMouseLL != nullptr) {
            UnhookWindowsHookEx(hMouseLL);
        }
        if (hKbdLL != nullptr) {
            UnhookWindowsHookEx(hKbdLL);
        }
        if (hHook != nullptr) {
            UnhookWinEvent(hHook);
        }
        g_bEatSynth.store(false, std::memory_order_relaxed);   // 线程退出即失效
        m_dwTid = 0;
    }

    // —— 2026-11-02 合成输入拦截回调（Agent 运行期，带 INJECTED 标志即吞） ——
    // 仅查标志位（微秒级，不卡输入流）；日志节流 10s 防频繁吞时刷盘。
    static LRESULT CALLBACK MouseLLProc(int a_nCode, WPARAM a_wP, LPARAM a_lP) {
        if (a_nCode == HC_ACTION
                && g_bEatSynth.load(std::memory_order_relaxed)
                && (reinterpret_cast<const MSLLHOOKSTRUCT*>(a_lP)->flags
                    & LLMHF_INJECTED) != 0) {
            g_uEatCount.fetch_add(1, std::memory_order_relaxed);
            EatLog(u8"mouse");
            return 1;   // 吞掉：Agent 的物理鼠标模拟无效化
        }
        return CallNextHookEx(nullptr, a_nCode, a_wP, a_lP);
    }

    static LRESULT CALLBACK KbdLLProc(int a_nCode, WPARAM a_wP, LPARAM a_lP) {
        if (a_nCode == HC_ACTION
                && g_bEatSynth.load(std::memory_order_relaxed)
                && (reinterpret_cast<const KBDLLHOOKSTRUCT*>(a_lP)->flags
                    & LLKHF_INJECTED) != 0) {
            g_uEatCount.fetch_add(1, std::memory_order_relaxed);
            EatLog(u8"keyboard");
            return 1;   // 吞掉：Agent 的物理键盘模拟无效化
        }
        return CallNextHookEx(nullptr, a_nCode, a_wP, a_lP);
    }

    static void EatLog(const char* a_sKind) {
        const qint64 iNow = QDateTime::currentMSecsSinceEpoch();
        qint64 iLast = g_iLastEatLog.load();
        if (iNow - iLast < 10000
                || !g_iLastEatLog.compare_exchange_strong(iLast, iNow)) {
            return;   // 节流：10 秒内只记一条（compare_exchange 失败=并发已记）
        }
        QFile f(QCoreApplication::applicationDirPath()
                + QStringLiteral("/debug.log"));
        if (f.open(QIODevice::WriteOnly | QIODevice::Append)) {
            f.write(QStringLiteral("[%1] [sandbox] 已拦截 Agent 物理输入模拟（%2，后续同类不重记）——请用 sandbox_* 工具消息级驱动\r\n")
                        .arg(QDateTime::currentDateTime().toString(
                                 QStringLiteral("yyyy-MM-dd HH:mm:ss")),
                             QString::fromUtf8(a_sKind))
                        .toUtf8());
        }
    }

    static void CALLBACK HookProc(HWINEVENTHOOK, DWORD, HWND a_hWnd,
                                  LONG a_lIdObject, LONG a_lIdChild, DWORD, DWORD) {
        if (a_lIdObject != OBJID_WINDOW || a_lIdChild != CHILDID_SELF) {
            return;
        }
        CSandboxManager* pMgr = g_pSbxMgrForHook.load(std::memory_order_acquire);
        if (pMgr == nullptr) {
            return;
        }
        const quintptr hVal = reinterpret_cast<quintptr>(a_hWnd);
        // 2026-10-08 崩溃修复（Compositer 实测 ACCESS_VIOLATION）：原先 postEvent 的
        //   receiver=管理器对象——原子指针只保证指针读取本身原子，load 与
        //   invokeMethod 之间若管理器销毁/析构推进，钩子线程仍会踩悬垂对象
        //   （Qt lockThreadPostEventList 读悬垂 threadData → 访问违例 0xFFFFFFFFFFFFFFFF，
        //   dump 实证）。改为投递到 qApp（进程内永活、threadData 稳定）：postEvent
        //   阶段不可能悬垂；lambda 在主线程执行时与析构天然串行，二次 atomic 复查
        //   丢弃过期窗口（Shutdown/换实例后的迟到窗口）。
        QMetaObject::invokeMethod(QCoreApplication::instance(), [pMgr, hVal]() {
            if (g_pSbxMgrForHook.load(std::memory_order_acquire) != pMgr) {
                return;   // 已 Shutdown/实例已替换：窗口事件过期丢弃
            }
            pMgr->ConsiderWindow(reinterpret_cast<HWND>(hVal));
        }, Qt::QueuedConnection);
    }
};

// ---------------------------------------------------------------------------
// 2026.09.26 用户启动豁免登记表（进程级静态）：UI 主动 ShellExecuteEx 启动的
//   程序（资源管理器单击/双击、打开方式）登记 pid，ConsiderWindow 对命中根
//   （自身或子进程）的新窗口不收纳不录像；句柄用 WaitForSingleObject 轮询除名，
//   防止 pid 复用后误豁免后续 Agent 窗口。
QList<QPair<DWORD, HANDLE>>& CSandboxManager::UserRoots() {
    static QList<QPair<DWORD, HANDLE>> s_aRoots;
    return s_aRoots;
}

QMutex& CSandboxManager::UserRootsMtx() {
    static QMutex s_oMtx;
    return s_oMtx;
}

// 2026.11.10 用户链持久化：登记根创建时刻（与 UserRoots 平行同键）+ 退出根历史。
//   实害链：双击 bat/启动器型 exe → 中转进程退出 → 豁免除名 → 链失去豁免 →
//   后代被 OnBirthScan 误登记 Agent 出生进程（janitor/退出清理误杀，日志实锤
//   wpscloudsvr.exe、code.exe、adb.exe）或被 ConsiderWindow 收纳隐形。历史表让
//   链上 (pid,created) 在根退出后仍可识别为用户链。
QHash<DWORD, qint64>& CSandboxManager::UserRootCreated() {
    static QHash<DWORD, qint64> s_oCreated;
    return s_oCreated;
}

QList<QPair<DWORD, qint64>>& CSandboxManager::UserChainHist() {
    static QList<QPair<DWORD, qint64>> s_aHist;
    return s_aHist;
}

QMutex& CSandboxManager::UserChainMtx() {
    static QMutex s_oMtx;
    return s_oMtx;
}

namespace {
// pid→创建时刻（Unix ms，与 sbx::BuildParentMap 同口径；拿不到记 0）。
qint64 PidCreateMs(HANDLE a_hProc) {
    if (a_hProc == nullptr) {
        return 0;
    }
    FILETIME ftC = {}, ftX = {}, ftK = {}, ftU = {};
    if (!GetProcessTimes(a_hProc, &ftC, &ftX, &ftK, &ftU)) {
        return 0;
    }
    LARGE_INTEGER li;
    li.HighPart = ftC.dwHighDateTime;
    li.LowPart = ftC.dwLowDateTime;
    return (li.QuadPart - 116444736000000000LL) / 10000;
}
constexpr int kUserChainHistMax = 128;   // 历史表 FIFO 上限（老条目即弃）
}   // namespace

void CSandboxManager::SnapshotUserChains(QList<QPair<DWORD, qint64>>* a_pRoots,
                                         QList<QPair<DWORD, qint64>>* a_pHist) {
    // 锁序 UserRootsMtx → UserChainMtx（与 ConsiderWindow 豁免块一致）。
    QMutexLocker oL(&UserRootsMtx());
    if (a_pRoots != nullptr) {
        a_pRoots->clear();
        const QHash<DWORD, qint64>& oCreated = UserRootCreated();
        for (const auto& pr : std::as_const(UserRoots())) {
            a_pRoots->append({pr.first, oCreated.value(pr.first, 0)});
        }
    }
    if (a_pHist != nullptr) {
        QMutexLocker oH(&UserChainMtx());
        *a_pHist = UserChainHist();
    }
}

bool CSandboxManager::UserChainHitInMaps(
        DWORD a_dwPid, const QList<QPair<DWORD, qint64>>& a_aRoots,
        const QList<QPair<DWORD, qint64>>& a_aHist,
        const QHash<DWORD, DWORD>& a_oMap,
        const QHash<DWORD, qint64>& a_oCreated) {
    if (a_dwPid == 0) {
        return false;
    }
    // 链上任一跳命中用户根（活/史）：pid 相等且创建时刻相等；created 任一端为 0
    //   （保护进程/快照缺失）退化为仅 pid 匹配——方向保守（少杀少收，误放 Agent
    //   程序可显式 add 补收），绝不因信息缺失把用户链判成 Agent 链。
    const auto fnHit = [&a_aRoots, &a_aHist](DWORD a_dwCur, qint64 a_iMs) {
        for (const auto& pr : a_aRoots) {
            if (pr.first == a_dwCur && (a_iMs == 0 || pr.second == 0
                                        || pr.second == a_iMs)) {
                return true;
            }
        }
        for (const auto& pr : a_aHist) {
            if (pr.first == a_dwCur && (a_iMs == 0 || pr.second == 0
                                        || pr.second == a_iMs)) {
                return true;
            }
        }
        return false;
    };
    const DWORD dwSelf = GetCurrentProcessId();
    DWORD dwCur = a_dwPid;
    qint64 iCurMs = a_oCreated.value(dwCur, 0);
    for (int i = 0; i < 64 && dwCur != 0 && dwCur != dwSelf; ++i) {   // 防环上限
        if (fnHit(dwCur, iCurMs)) {
            return true;
        }
        const DWORD dwNext = a_oMap.value(dwCur, 0);
        if (dwNext == 0) {
            break;
        }
        dwCur = dwNext;
        iCurMs = a_oCreated.value(dwCur, 0);
    }
    return fnHit(dwCur, iCurMs);
}

bool CSandboxManager::IsUserChainPid(DWORD a_dwPid) {
    // 自取锁短临界区：先快照用户根（UserRootsMtx → UserChainMtx），再现拍进程
    //   快照（静态方法无实例状态；开销毫秒级，仅击杀前复核/排查用，非热路径）。
    QList<QPair<DWORD, qint64>> aRoots, aHist;
    SnapshotUserChains(&aRoots, &aHist);
    QHash<DWORD, DWORD> oMap;
    QHash<DWORD, qint64> oCreated;
    sbx::BuildParentMap(oMap, oCreated);
    return UserChainHitInMaps(a_dwPid, aRoots, aHist, oMap, oCreated);
}

void CSandboxManager::PruneUserRoots() {
    // 调用方持 UserRootsMtx（ConsiderWindow）。句柄已信号 = 进程已退：关句柄除名。
    //   nullptr 句柄 = 无生命周期跟踪（测试/无句柄登记）＝永久豁免，不除名。
    //   2026.11.10 除名时 (pid,created) 移入历史表（用户链持久化）：中转进程退出
    //   后其链上后代（bat 内程序/启动器拉起的主进程）仍可识别为用户链，防误登记
    //   Agent 出生进程（误杀实害见 UserRootCreated 注）。
    auto& aRoots = UserRoots();
    for (int i = aRoots.size() - 1; i >= 0; --i) {
        const HANDLE h = aRoots.at(i).second;
        if (h != nullptr && WaitForSingleObject(h, 0) == WAIT_OBJECT_0) {
            const qint64 iMs = UserRootCreated().take(aRoots.at(i).first);
            if (iMs > 0) {
                QMutexLocker oH(&UserChainMtx());
                auto& aHist = UserChainHist();
                // 同 (pid,created) 去重（重复登记同 pid 场景）。
                bool bDup = false;
                for (const auto& pr : aHist) {
                    if (pr.first == aRoots.at(i).first && pr.second == iMs) {
                        bDup = true;
                        break;
                    }
                }
                if (!bDup) {
                    aHist.append({aRoots.at(i).first, iMs});
                    while (aHist.size() > kUserChainHistMax) {
                        aHist.removeFirst();   // FIFO：老条目即弃
                    }
                }
            }
            CloseHandle(h);
            aRoots.removeAt(i);
        }
    }
}

void CSandboxManager::RegisterUserRoot(DWORD a_dwPid, HANDLE a_hProc) {
    // 句柄所有权移交登记表（退出/除名时关闭）；重复 pid 不重复登记（多余句柄就地关闭）。
    if (a_dwPid == 0) {
        if (a_hProc != nullptr) {
            CloseHandle(a_hProc);
        }
        return;
    }
    {
        QMutexLocker oL(&UserRootsMtx());
        // 2026.11.10 登记时记录创建时刻（用户链判定用；句柄尚活必可取）。
        UserRootCreated().insert(a_dwPid, PidCreateMs(a_hProc));
        for (const auto& pr : std::as_const(UserRoots())) {
            if (pr.first == a_dwPid) {
                if (a_hProc != nullptr) {
                    CloseHandle(a_hProc);
                }
                return;
            }
        }
        UserRoots().append({a_dwPid, a_hProc});
    }
    // 兑底网：登记前窗口已被收纳（ShellExecuteEx 泵消息竞态致判定
    //   先行）→ 立即还原停录像，把窗口还给用户。复用钩子路由的实例静态指针。
    if (CSandboxManager* pMgr = g_pSbxMgrForHook.load(std::memory_order_acquire)) {
        pMgr->RestoreEntriesOfPid(a_dwPid);
    }
}

void CSandboxManager::ClearUserRoots() {
    QMutexLocker oL(&UserRootsMtx());
    {
        QMutexLocker oH(&UserChainMtx());
        UserChainHist().clear();       // 测试隔离：历史一并清（防用例互染）
    }
    UserRootCreated().clear();
    for (const auto& pr : std::as_const(UserRoots())) {
        if (pr.second != nullptr) {
            CloseHandle(pr.second);
        }
    }
    UserRoots().clear();
}

void CSandboxManager::RestoreEntriesOfPid(DWORD a_dwPid) {
    // 2026-10-01 UI 线程调用（RegisterUserRoot 兑底网）：tryLock 短等待——沙箱命令在
    //   工作线程执行时可能持锁很久，UI 不能等；拿不到锁延迟重试一次，再不行交扫描兜底。
    if (!m_mtxState.tryLock(500)) {
        QTimer::singleShot(2000, this, [this, a_dwPid]() {
            if (m_mtxState.tryLock(500)) {
                RestoreEntriesOfPidLocked(a_dwPid);
                m_mtxState.unlock();
            } else {
                qWarning("[CSandboxManager] 兑底还原 pid=%lu 未获锁（沙箱忙），交周期扫描处理", a_dwPid);
            }
        });
        return;
    }
    RestoreEntriesOfPidLocked(a_dwPid);
    m_mtxState.unlock();
}

void CSandboxManager::RestoreEntriesOfPidLocked(DWORD a_dwPid) {
    // 快照 hwnd 后逐个还原（RestoreWindowEx 内部 removeAt 会移动下标）。
    //   调用方持 m_mtxState。
    QList<HWND> aHit;
    for (const SEntry& st : std::as_const(m_aEntries)) {
        if (st.dwPid == a_dwPid) {
            aHit.append(st.h);
        }
    }
    for (HWND h : aHit) {
        RestoreWindowEx(h);
    }
}

// ---------------------------------------------------------------------------
CSandboxManager::CSandboxManager(QObject* a_pParent)
    : QObject(a_pParent) {
    m_tSweep.setInterval(1200);
    connect(&m_tSweep, &QTimer::timeout, this, &CSandboxManager::OnSweep);
    // 2026-10-26 出生登记（机制见头文件注释）：趁 Agent 进程链活着发现新出生
    //   后代。250ms：Agent 脚本 Start-Process 后多带 Start-Sleep（链活数秒），
    //   快照/toolhelp 全表 ~1ms，常态占用可忽略。
    m_tBirth.setInterval(250);
    connect(&m_tBirth, &QTimer::timeout, this, &CSandboxManager::OnBirthScan);
}

CSandboxManager::~CSandboxManager() {
    Shutdown();
}

void CSandboxManager::SetConfig(const SSbxCfg& a_stCfg) {
    // 持锁写：工作线程 Execute/ExecuteLocked 持 m_mtxState 读同一结构（status/
    //   capture 分支），非原子结构无锁并发写=撕裂读风险。
    QMutexLocker oL(&m_mtxState);
    m_stCfg = a_stCfg;
    m_stCfg.iFps = qBound(1, m_stCfg.iFps, 15);
    m_stCfg.iRetainDays = qBound(1, m_stCfg.iRetainDays, 365);
    // 2026-11-02 配置热更同步拦截生效位（开关即时生效）。
    g_bEatSynth.store(m_stCfg.bBlockSynth && m_bAgentActive && m_stCfg.bEnable,
                      std::memory_order_relaxed);
}

QString CSandboxManager::RecordDir() const {
    return QCoreApplication::applicationDirPath() + QStringLiteral("/sandbox/rec");
}

QString CSandboxManager::ShotDir() const {
    return QCoreApplication::applicationDirPath() + QStringLiteral("/sandbox/shot");
}

void CSandboxManager::SetProjectRoot(const QString& a_sRoot) {
    // 持锁写：钩子线程经 ConsiderWindow→IsProjectTestPid/AddWindow 在 m_mtxState
    //   下读 m_sProjRoot（QString 隐式共享，无锁并发读写可致 d 指针撕裂/引用
    //   计数竞争——切工程瞬间恰有测试窗口弹出时可能崩溃）。
    QMutexLocker oL(&m_mtxState);
    m_sProjRoot = a_sRoot;
}

// 2026-10-08 跨实例续收纳扫描：枚举全部带幽灵标记的顶层窗口（上个 AutoCode
//   实例收纳中残留——正常退出时在册窗口被还原，但还原后的窗口标记已清；这里
//   处理的是「标记仍在」的少数：上个实例崩溃被强杀、或本实例启动早于其退出
//   还原竞态等）。窗口进程 exe 在当前工程目录内 → GhostAndTrack 续收纳（窗口
//   保持隐形，Agent 可继续 sandbox_* 操控）；其余（与本工程无关/拿不准的）
//   还原成可见由用户处置——替代旧的无差别 RestoreAllMarked（会把刚续收纳的
//   窗口又还原掉）。
// 2026-10-09 修「用户软件窗口反复自动消失/出现」（本机制两处过度行为实测暴露）：
//   ①「曾收纳」标记无时效——工程内软件只要被 Agent 测过一次，此后每次启动/
//     切工程都被强制隐形、退出又还原，用户一天重启多次就反复消失/出现。现标记
//     值=还原时刻，续收纳仅认最近 kAdoptFreshMs（10 分钟）内的窗口——超龄=Agent
//     早不再测它、用户可能正在用 → 清标记恢复常态，永不再自动收走。
//   ②多实例越权——实例 B 的本扫描会把实例 A 正在沙箱管理的窗口强制还原（A 的
//     内存表仍认为在册，Agent 测试现场被打断）。现按 kPropGhost 值（收纳者 PID）
//     互斥：收纳者是活着的其他实例 → 跳过不动（各管各的）；死了才是崩溃残留。
void CSandboxManager::ReadoptProjectWindows() {
    constexpr ULONG kAdoptFreshMs = 10 * 60 * 1000;   // 续收纳时效窗：最近还原 10 分钟内
    const DWORD dwSelf = GetCurrentProcessId();
    struct SCtx {
        QVector<QPair<HWND, DWORD>> aMarked;
    } stCtx;
    struct SEnum {
        static BOOL CALLBACK Proc(HWND a_hWnd, LPARAM a_lParam) {
            auto* pCtx = reinterpret_cast<SCtx*>(a_lParam);
            // 幽灵中（崩溃/强杀残留）或带「曾收纳」标记（上个实例退出还原后留存）
            // 都算候选——后者正是跨实例主场景：窗口已被还原成可见。
            if (sbx::IsGhosted(a_hWnd) || sbx::HasAdoptMark(a_hWnd)) {
                DWORD dwPid = 0;
                GetWindowThreadProcessId(a_hWnd, &dwPid);
                pCtx->aMarked.append({ a_hWnd, dwPid });
            }
            return TRUE;
        }
    };
    EnumWindows(SEnum::Proc, reinterpret_cast<LPARAM>(&stCtx));
    // 前缀根规范化：去尾斜杠再统一补一个，防「E:/x/」+"/"="E:/x//" 前缀误判。
    QString sRoot = QDir::fromNativeSeparators(m_sProjRoot).toLower();
    if (!sRoot.isEmpty()) {
        while (sRoot.endsWith(QLatin1Char('/'))) {
            sRoot.chop(1);
        }
        sRoot += QLatin1Char('/');
    }
    const ULONG dwNow = GetTickCount();
    // 收纳/还原循环持状态锁：GhostAndTrack/RebuildCacheLocked 的契约是「调用方
    //   持 m_mtxState」，而本函数在 Start 与每次切工程时跑——工作线程
    //   ExecuteLocked 正持同锁改 m_aEntries，无锁并发写同一 QList 可容器损坏。
    QMutexLocker oL(&m_mtxState);
    for (const auto& pr : std::as_const(stCtx.aMarked)) {
        const HWND h = pr.first;
        // 实例互斥：幽灵中且收纳者是活着的其他实例（本窗口归它管）→ 不越权
        //   动它。OpenProcess 成功即活着（已退 pid 返回失败）；极小概率 pid 被
        //   无关进程复用 → 误判「别人在管」而跳过，方向保守（不动），无害。
        if (sbx::IsGhosted(h)) {
            const DWORD dwOwner = sbx::GhostOwnerPid(h);
            if (dwOwner != 0 && dwOwner != dwSelf) {
                if (HANDLE hO = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, dwOwner)) {
                    CloseHandle(hO);
                    continue;   // 别的活实例正在管理：跳过
                }
            }
        }
        const bool bInProject = !sRoot.isEmpty()
            && QDir::fromNativeSeparators(sbx::ExePathOfPid(pr.second)).toLower().startsWith(sRoot);
        if (sbx::IsGhosted(h)) {
            // 崩溃/强杀残留（收纳者已死）：保持隐形逻辑——工程内续收纳入册供
            //   Agent 接续操控；工程外还原可见由用户处置。
            if (bInProject) {
                GhostAndTrack(h, kGhostReadopt);   // 在册查重幂等（见 GhostAndTrack 头部）
            } else {
                sbx::RestoreWindow(h);
            }
        } else if (bInProject
                   && (dwNow - sbx::AdoptMarkTick(h)) < kAdoptFreshMs) {
            // 可见 + 带标记 + 刚还原不久 + 工程内 = Agent 会话还在继续（实例重启
            //   间隙通常几十秒）→ 续收纳重新隐形。
            GhostAndTrack(h, kGhostReadopt);
        } else {
            // 超龄标记 / 工程外：Agent 早不再测它（用户可能在用）→ 清标记恢复
            //   常态，不再自动收走。此前无时效版本会把用户正在用的工程内软件
            //   反复收走又还原（每次启动/切工程一轮）。
            sbx::ClearAdoptMark(h);
        }
    }
}

void CSandboxManager::Start() {
    if (m_bStarted) {
        return;
    }
    m_bStarted = true;
    m_bRecOn = m_stCfg.bRecord;
    // ① 孤儿处理（ReadoptProjectWindows 一体承担）：工程内残留窗口续收纳保持
    //   隐形，其余带标记的（崩溃残留/无关进程）保守还原成可见由用户处置。
    ReadoptProjectWindows();
    // ② 录像保留清理：超期 MP4 删除（启动一次即够）。
    QDir stRecDir(RecordDir());
    if (stRecDir.exists()) {
        const qint64 iCut = QDateTime::currentMSecsSinceEpoch()
                          - qint64(m_stCfg.iRetainDays) * 24 * 3600 * 1000;
        for (const QFileInfo& stFi : stRecDir.entryInfoList(
                 QStringList() << QStringLiteral("*.mp4"), QDir::Files)) {
            if (stFi.lastModified().toMSecsSinceEpoch() < iCut) {
                QFile::remove(stFi.absoluteFilePath());
            }
        }
    }
    // ③ 钩子 + 周期扫描（总开关开才收纳；关时仅保留命令通道与孤儿还原）。
    //   2026-11-02：钩子线程的启动条件扩为 AutoGhost ∥ BlockSynth——物理输入
    //   拦截（LL 钩子）与窗口收纳（WinEvent）共用该线程；用户关自动收纳但开
    //   拦截时也要起线程（ConsiderWindow 内部因 AutoGhost=false 不收纳，无副作用）。
    if (m_stCfg.bEnable) {
        g_pSbxMgrForHook.store(this, std::memory_order_release);
        if (m_stCfg.bAutoGhost || m_stCfg.bBlockSynth) {
            auto* pHook = new CSbxHookThread(this);
            pHook->setObjectName(QStringLiteral("sbxHook"));
            m_pHookTh = pHook;
            // 2026-10-08 同崩溃修复同类：捕获 this 的 lambda 若晚于管理器析构执行
            //   （finished 排队到主线程时管理器已亡）→ 同类悬垂。改 QPointer 守护。
            QPointer<CSandboxManager> pSelf(this);
            connect(pHook, &QThread::finished, pHook, [pSelf, pHook]() {
                if (!pSelf.isNull() && pSelf->m_pHookTh == pHook) {
                    pSelf->m_pHookTh = nullptr;
                }
                pHook->deleteLater();
            });
            pHook->start();
        }
        m_tSweep.start();
        m_tBirth.start();   // 2026-10-26 出生登记扫描（与收纳同步开关）
    }
}

void CSandboxManager::Shutdown() {
    m_tSweep.stop();
    m_tBirth.stop();   // 2026-10-26 出生登记随停
    QList<DWORD> aBornPids;
    {
        QMutexLocker oL(&m_mtxBorn);
        aBornPids = m_aAgentBorn.keys();
        m_aAgentBorn.clear();   // 重启后旧登记不可信（进程树已换）
        m_aBornRoot.clear();
        m_aAgentBornExited.clear();   // 2026-11-19 过期册同理不可信，一并清
        m_aSeenPids.clear();
    }
    // 2026-10-26 退出兑底清理：AutoCode 退出 = 全部 Agent 已停，出生登记中
    //   仍存活的被测/拉起进程（pwsh 断链脱管的记事本、测试实例等）一并终结
    //   （KillProcTree 只能杀 runner 树，pwsh 秒退后的孙子管不到——QuickTool
    //   实测记事本残留即此形态）。用户自己开的程序从未入册，不受影响。
    //   2026.11.10 击杀前用户链终审（实害根治）：历史口径上线前误入册的用户
    //   中转链（wpscloudsvr.exe、code.exe 实锤）在此被杀——用户报告「关闭
    //   AutoCode 时程序自动消失」。命中用户链（活/史）即除名不杀。
    QList<QPair<DWORD, qint64>> aUserRootsExit, aUserHistExit;
    SnapshotUserChains(&aUserRootsExit, &aUserHistExit);
    for (const DWORD dwPid : aBornPids) {
        // 2026-10-28 双保险：绝不自缴/绝不杀 AutoCode 自家进程（同 janitor，静默退出根修）
        if (dwPid == GetCurrentProcessId()) {
            continue;
        }
        {
            QMutexLocker oMap(&m_mtxPidMap);
            if (UserChainHitInMaps(dwPid, aUserRootsExit, aUserHistExit,
                                   m_oParentMap, m_oParentCreated)) {
                JanitorKillLog(dwPid, sbx::ExePathOfPid(dwPid), 0,
                               QStringLiteral("skip-user-chain"));
                QMutexLocker oL(&m_mtxBorn);
                m_aAgentBorn.remove(dwPid);
                m_aBornRoot.remove(dwPid);
                continue;
            }
        }
        const QString sImg = sbx::ExePathOfPid(dwPid);
        // 只匹配镜像文件名（同 janitor，防全路径误豁免）
        if (QFileInfo(sImg).fileName().contains(QLatin1String("autocode"), Qt::CaseInsensitive)) {
            JanitorKillLog(dwPid, sImg, 0, QStringLiteral("skip-autocode-image"));
            continue;
        }
        // 2026-10-30 永不杀 conhost：杀控制台宿主 = 向所有挂靠进程发控制台关闭，
        //   连坐杀掉共享同控制台的无幸进程（实测 janitor 击杀 grand 挂靠的
        //   conhost → 被豁免的 AutoCode 镜像退出码 0xC000013A 连带死亡，
        //   BornJanitorSparesAutocodeImage 三连跑红）。控制台随最后一个挂靠
        //   进程退出自然消亡，无需也不可显式终结。
        if (QString::compare(QFileInfo(sImg).fileName(), QLatin1String("conhost.exe"),
                             Qt::CaseInsensitive) == 0) {
            JanitorKillLog(dwPid, sImg, 0, QStringLiteral("skip-console-host"));
            continue;
        }
        if (HANDLE hP = OpenProcess(PROCESS_TERMINATE, FALSE, dwPid)) {
            TerminateProcess(hP, 1);
            CloseHandle(hP);
            JanitorKillLog(dwPid, sImg, 0, QStringLiteral("shutdown-sweep"));
        }
    }
    g_pSbxMgrForHook.store(nullptr, std::memory_order_release);
    g_bSbxAgentActive.store(false, std::memory_order_relaxed);   // 退出即非 Agent 运行态
    m_aPendingGhosts.clear();   // 宽限期待定作废（定时器 lambda 有窗口有效性复判）
    // 停钩子线程（SetWinEventHook 要求安装线程自己 Unhook）。
    // 2026.09.28 有限等待线程退出：不等得重雪旧实现（QThread 父子托管）
    //   ——线程仍在跑时对象被析构会 qFatal 直接终止进程。
    if (m_pHookTh != nullptr) {
        auto* pHook = static_cast<CSbxHookThread*>(m_pHookTh);
        pHook->StopHook();
        if (!pHook->wait(2000)) {
            // 卡在 UnhookWinEvent：摘离父子托管并放弃回收——线程对象以 this 为父，
            //   若仍在运行就被 ~QObject 连带 delete 会触发 qFatal「Destroyed while
            //   thread is still running」直接终止进程（泄漏优于终止；进程即将退出）。
            qWarning("[CSandboxManager] 钩子线程未在 2s 内退出（可能卡在 UnhookWinEvent），放弃回收");
            pHook->setParent(nullptr);
        }
        m_pHookTh = nullptr;   // finished→deleteLater 已挂，对象由事件循环回收
    }
    // 全部还原 + 停录像。2026-10-08 退出还原保留「曾收纳」标记（kPropAdopt）：
    //   继任实例（版本更新/重开）扫描到它 + 窗口进程 exe 在工程目录内 → 续收纳
    //   重新隐形；否则该窗口被还原成可见且新实例的进程树出身判定永不再认它
    //   （祖先是已退出实例的后代），Agent 继续测试就裸奔在用户桌面（Compositer
    //   工程实测）。用户主动还原（对话框/restore 命令）仍走清标记语义。
    if (m_mtxState.tryLock(2000)) {
        // 2026-10-01 tryLock：工作线程卡在长 UIA 操作时退出不能无限等，拿不到锁跳过
        //   内存表还原——SetProp 幽灵标记由下方 RestoreAllMarked 兑底。
        while (!m_aEntries.isEmpty()) {
            const HWND h = m_aEntries.first().h;
            StopRecorderOf(0);
            sbx::RestoreWindow(h, true);   // 退出还原：保留 adopt 标记
            m_aEntries.removeAt(0);
        }
        RebuildCacheLocked();
        m_mtxState.unlock();
    } else {
        qWarning("[CSandboxManager] Shutdown 未获状态锁（沙箱命令仍在执行），内存表还原跳过");
    }
    sbx::RestoreAllMarked(true);   // 兑底（含命令通道手工收纳的；同样保留 adopt 标记）
    m_bStarted = false;
}

void CSandboxManager::ReloadConfig() {
    if (!m_bStarted) {
        Start();
        return;
    }
    if (m_stCfg.bEnable) {
        if (!m_tSweep.isActive()) {
            m_tSweep.start();
        }
        if (!m_tBirth.isActive()) {
            m_tBirth.start();
        }
        // 2026-11-02：热更补起钩子线程（启动时 AutoGhost/BlockSynth 均关、运行中
        //   开任一）——条件与 Start③一致；WinEvent/LL 钩子随线程常驻。
        if (m_pHookTh == nullptr && (m_stCfg.bAutoGhost || m_stCfg.bBlockSynth)) {
            auto* pHook = new CSbxHookThread(this);
            pHook->setObjectName(QStringLiteral("sbxHook"));
            m_pHookTh = pHook;
            QPointer<CSandboxManager> pSelf(this);
            connect(pHook, &QThread::finished, pHook, [pSelf, pHook]() {
                if (!pSelf.isNull() && pSelf->m_pHookTh == pHook) {
                    pSelf->m_pHookTh = nullptr;
                }
                pHook->deleteLater();
            });
            pHook->start();
        }
    } else {
        m_tSweep.stop();
        m_tBirth.stop();
    }
    m_bRecOn = m_stCfg.bRecord;
}

// ---------------------------------------------------------------------------
// 进程树与收纳
// ---------------------------------------------------------------------------
bool CSandboxManager::TreePid(DWORD a_dwPid) {
    if (m_aManualRoots.contains(a_dwPid)) {
        return true;
    }
    // 2026-10-26 并发写防护：钩子/UI/工作线程都会触发重建，QHash 并发写损坏
    //   结构会死循环（出生登记 250ms 扫描实测必现挂死）——pid 表统一 m_mtxPidMap
    //   串行化；锁序恒为 m_mtxState → m_mtxPidMap → m_mtxBorn（绝不反向嵌套）。
    QMutexLocker oMap(&m_mtxPidMap);
    const qint64 iNow = QDateTime::currentMSecsSinceEpoch();
    if (m_oParentMap.isEmpty() || iNow - m_iMapBuiltMs > 500) {
        sbx::BuildParentMap(m_oParentMap, m_oParentCreated);
        m_iMapBuiltMs = iNow;
    }
    return sbx::IsDescendantOf(a_dwPid, GetCurrentProcessId(), m_oParentMap,
                               m_oParentCreated);
}

// pid 父查询（2026-10-26 并发写防护：全部 m_oParentMap 读写统一走 m_mtxPidMap）。
DWORD CSandboxManager::ParentOfPid(DWORD a_dwPid) const {
    QMutexLocker oMap(&m_mtxPidMap);
    return m_oParentMap.value(a_dwPid, 0);
}

// 2026-11-19 断链兑底父归因过期册 TTL（兑底年龄窗口 10 分钟 + 冗余）。
static constexpr qint64 kAgentBornExitTtlMs = 15LL * 60 * 1000;

// ---------------------------------------------------------------------------
// 2026-10-26 出生登记（机制见头文件注释）：链活期间发现 Agent 后代新进程。
//   UI 线程定时器；全量快照 + 差分；登记表跨线程（UI写/钩子读）用 m_mtxBorn。
// ---------------------------------------------------------------------------
void CSandboxManager::OnBirthScan() {
    if (!m_stCfg.bEnable || !m_bStarted) {
        return;
    }
    // pid→(创建时刻, 根 runner)：根 = 出生时链上最顶祖先（父==本进程的那个），
    // janitor 按它判定「这个 Agent 已收工」。
    QHash<DWORD, QPair<qint64, DWORD>> aNewBorn;
    QSet<DWORD> aNow;
    // 2026.11.10 用户链快照：入 pidMap 锁前取（锁序 UserRootsMtx → UserChainMtx
    //   → pidMap）。用户 UI 启动链（双击 bat 内的程序/启动器型 exe 的主进程）
    //   会被 IsDescendantOf 误判为 Agent 后代——此前直接登记 m_aAgentBorn，根退出
    //   后被 janitor-root-dead 击杀、关闭 AutoCode 时被 shutdown-sweep 击杀
    //   （日志实锤 wpscloudsvr.exe、code.exe、adb.exe）。链上命中用户根（活/史）
    //   即不入册。
    QList<QPair<DWORD, qint64>> aUserRoots, aUserHist;
    SnapshotUserChains(&aUserRoots, &aUserHist);
    {
        // 2026-10-26 并发写防护：与 TreePid/兑底判定同一 m_mtxPidMap 串行化。
        QMutexLocker oMap(&m_mtxPidMap);
        sbx::BuildParentMap(m_oParentMap, m_oParentCreated);
        m_iMapBuiltMs = QDateTime::currentMSecsSinceEpoch();
        const DWORD dwSelf = GetCurrentProcessId();
        for (auto it = m_oParentMap.constBegin(); it != m_oParentMap.constEnd(); ++it) {
            aNow.insert(it.key());
        }
        for (const DWORD dwPid : aNow) {
            if (m_aSeenPids.contains(dwPid)) {
                continue;   // 非新增（首次启动时全表均新，但非后代会被下面过滤）
            }
            // 2026-10-28 自 exclusion（静默退出根修）：IsDescendantOf(自身,自身) 恒为 TRUE，启动后
            //   首拍扫描（m_aSeenPids 空）必然把自己登记为“agent 后代”——root=explorer
            //   常态被 janitor 豁免，但会话 explorer（RustDesk/RDP 会话壳）一旦退出 root 判死，
            //   宽限(10min)到点 janitor 即把主进程自身 TerminateProcess(self,1)——零痕迹静默
            //   退出（多机同签名实害）；且 self 在册时 IsAgentBornPid(self) 恒真，钩子会把
            //   自己主窗幽灵化（表现为界面消失/无响应）。自身永不入册。
            if (dwPid == dwSelf) {
                continue;
            }
            // 直接子（父=本进程）= 用户经 UI ShellExecuteEx 启动的形态，不登记
            //（与宽限期 bUserLaunchLike 启发同口径；sandbox launch 走手工根另册）。
            if (m_oParentMap.value(dwPid, 0) == dwSelf) {
                continue;
            }
            if (!sbx::IsDescendantOf(dwPid, dwSelf, m_oParentMap, m_oParentCreated)) {
                continue;
            }
            // 2026.11.10 用户链排除：链上命中用户豁免根（活/史）＝用户 UI 启动的
            //   中转链，非 Agent 后代，不入出生登记（janitor/退出清理均不杀）。
            if (UserChainHitInMaps(dwPid, aUserRoots, aUserHist,
                                   m_oParentMap, m_oParentCreated)) {
                continue;
            }
            DWORD dwRoot = dwPid;
            for (int g = 0; g < 32; ++g) {   // 链爬到父==self 的那层即根
                const DWORD p = m_oParentMap.value(dwRoot, 0);
                if (p == 0 || p == dwSelf) {
                    break;
                }
                dwRoot = p;
            }
            aNewBorn.insert(dwPid, {m_oParentCreated.value(dwPid, 0), dwRoot});
        }
    }
    m_aSeenPids = aNow;
    // 2026-10-26 janitor：根 runner 已退出（快照无根）且登记超宽限的遗留后代
    //   → 兑底终结（QuickTool 实测：助手测「双击图标拉起程序」拉起的记事本
    //   断言后不杀，泄漏成堆；用户明确要求收尾清理）。终结在 born/pidMap 锁外
    //   做（TerminateProcess 可能慢）；终结前比对创建时刻防 pid 复用误杀。
    QList<DWORD> aKill;
    // 2026.11.10 击杀前用户链复核用快照（锁外取：锁序 UserRootsMtx → UserChainMtx，
    //   后续判定段内自取 pidMap 短锁，锁序一致）。
    QList<QPair<DWORD, qint64>> aUserRootsNow, aUserHistNow;
    SnapshotUserChains(&aUserRootsNow, &aUserHistNow);
    {
        QMutexLocker oL(&m_mtxBorn);
        for (auto it = aNewBorn.constBegin(); it != aNewBorn.constEnd(); ++it) {
            m_aAgentBorn.insert(it.key(), it.value().first);
            m_aBornRoot.insert(it.key(), it.value().second);
        }
        const qint64 iNowMs = QDateTime::currentMSecsSinceEpoch();
        for (auto it = m_aAgentBorn.begin(); it != m_aAgentBorn.end();) {
            if (!aNow.contains(it.key())) {
                // 进程退出（快照消失）→ 除名；pid 复用由创建时刻匹配兑底。
                //   2026-11-19 除名前转入过期册（15 分钟 TTL）：断链兑底父归因
                //   需要——Agent 经中间 shell 启动被测程序后 shell 闪退，其
                //   启动的被测程序仍可归因；用户终端/其他软件启动器查不到。
                m_aAgentBornExited.insert(it.key(), qMakePair(it.value(), iNowMs));
                m_aBornRoot.remove(it.key());
                it = m_aAgentBorn.erase(it);
                continue;
            }
            const DWORD dwRoot = m_aBornRoot.value(it.key(), 0);
            const bool bRootDead = (dwRoot == 0) || !aNow.contains(dwRoot);
            if (bRootDead && iNowMs - it.value() > m_iBornJanitorGraceMs) {
                aKill.append(it.key());
            }
            ++it;
        }
        // 2026-11-19 过期册 TTL 清理：退出逾 15 分钟的登记不再供父归因查询
        //   （兑底年龄窗口 10 分钟 + 冗余；防过期册无限增长）。
        for (auto it = m_aAgentBornExited.begin(); it != m_aAgentBornExited.end();) {
            if (iNowMs - it.value().second > kAgentBornExitTtlMs) {
                it = m_aAgentBornExited.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (const DWORD dwPid : aKill) {
        qint64 iBornAt = 0;
        DWORD dwRootNow = 0;
        {
            QMutexLocker oL(&m_mtxBorn);   // 先 born 后 pidMap，两段不嵌套（锁序）
            iBornAt = m_aAgentBorn.value(dwPid, 0);
            dwRootNow = m_aBornRoot.value(dwPid, 0);
        }
        // 2026-10-30 死循环根修：skip/不匹配的条目必须除名——登记表只在进程退出时
        //   除名，若此处 continue 留册，每轮 sweep（125ms）都会重新判定「根死+超宽限」
        //   → 再次进 aKill → 再次 skip，实测 8 条/秒无限刷日志（QuickTool 实例 78
        //   分钟刷 3.7 万条 janitor_kills.log 至 7MB）。除名后 m_aSeenPids 仍含该
        //   pid（存活期间不会重新登记），一次判存、永不重试。
        auto fnUnregister = [this](DWORD a_dwPid) {
            QMutexLocker oL(&m_mtxBorn);
            m_aAgentBorn.remove(a_dwPid);
            m_aBornRoot.remove(a_dwPid);
        };
        bool bMatch = false;
        bool bUserChain = false;   // 2026.11.10 用户链复核（命中则不杀只除名）
        {
            QMutexLocker oMap(&m_mtxPidMap);
            bMatch = (iBornAt != 0) && m_oParentCreated.value(dwPid, 0) == iBornAt;
            // 2026.11.10 击杀前用户链复核（双保险）：登记可能在历史表口径上线前
            //   已入册，或根在登记后才被识别——杀前终审，命中用户链即除名不杀。
            //   复用登记时快照的父表（快照龄 <250ms，链信息可信）。
            if (bMatch) {
                bUserChain = UserChainHitInMaps(dwPid, aUserRootsNow, aUserHistNow,
                                                m_oParentMap, m_oParentCreated);
            }
        }
        if (!bMatch) {
            fnUnregister(dwPid);   // pid 复用/信息缺失：除名防无限重试
            continue;
        }
        if (bUserChain) {
            const QString sImgU = sbx::ExePathOfPid(dwPid);
            JanitorKillLog(dwPid, sImgU, dwRootNow, QStringLiteral("skip-user-chain"));
            fnUnregister(dwPid);
            continue;
        }
        // 2026-10-28 双保险：绝不自缴；绝不杀 AutoCode 自家进程（误领养链在会话
        //   explorer 死亡等场景下可能罩住主程序/兄弟实例——janitor 职责只是清理
        //   助手拉起的测试残留进程）。击杀落审计日志供回溯。
        if (dwPid == GetCurrentProcessId()) {
            fnUnregister(dwPid);
            continue;
        }
        const QString sImg = sbx::ExePathOfPid(dwPid);
        // 只匹配镜像文件名（全路径含项目目录名 AutoCode 会误豁免工程内测试残留）
        if (QFileInfo(sImg).fileName().contains(QLatin1String("autocode"), Qt::CaseInsensitive)) {
            JanitorKillLog(dwPid, sImg, dwRootNow, QStringLiteral("skip-autocode-image"));
            fnUnregister(dwPid);   // 自家镜像永不杀：一次判存即除名，不再重试
            continue;
        }
        // 2026-10-30 永不杀 conhost（同 Shutdown 扫描，连坐风险见彼处注）：控制台
        //   宿主挂靠进程全部退出后自然消亡，显式终结会连带杀死共享控制台的
        //   无幸进程（被测程序/助手拉起的工具等）。
        if (QString::compare(QFileInfo(sImg).fileName(), QLatin1String("conhost.exe"),
                             Qt::CaseInsensitive) == 0) {
            JanitorKillLog(dwPid, sImg, dwRootNow, QStringLiteral("skip-console-host"));
            fnUnregister(dwPid);
            continue;
        }
        if (HANDLE hP = OpenProcess(PROCESS_TERMINATE, FALSE, dwPid)) {
            TerminateProcess(hP, 1);
            CloseHandle(hP);
            JanitorKillLog(dwPid, sImg, dwRootNow, QStringLiteral("janitor-root-dead"));
        }
    }
}

bool CSandboxManager::IsAgentBornPid(DWORD a_dwPid) const {
    if (a_dwPid == 0) {
        return false;
    }
    qint64 iBornAt = 0;
    {
        QMutexLocker oL(&m_mtxBorn);
        const auto it = m_aAgentBorn.constFind(a_dwPid);
        if (it == m_aAgentBorn.constEnd()) {
            return false;
        }
        iBornAt = it.value();
    }
    // 创建时刻必须仍一致（pid 复用防护；在 pid 表锁下比对，不与 born 嵌套）。
    QMutexLocker oMap(&m_mtxPidMap);
    return m_oParentCreated.value(a_dwPid, 0) == iBornAt;
}

bool CSandboxManager::IsProjectTestPid(DWORD a_dwPid) {
    // 断链兑底（见 ConsiderWindowImpl 2026-10-14 注）：树外但像「Agent 刚启动的
    //   被测工程产物」的窗口进程。五重限定压误伤：
    //   ⓪ 2026-11-19 Agent 活跃闸（对齐 IsTempArtifactPid 既有口径）：Agent
    //     空闲期的断链兑底一律关闭——用户自己跑程序不收。
    //   ④ 2026-11-19 父归因（用户实害：从终端启动工程内宿主 exe 用毕关终端，
    //     ①②③撞齐被当 Agent 被测产物批量幽灵化）：直接父 pid 必须能归因到
    //     Agent 出生链（活册/过期册，ParentAgentAttributed）。查不到=父是
    //     用户终端/其他软件的启动器——其他软件启动的进程窗口永不兑底收纳。
    //   ① 工程根非空且 exe 路径在工程根内（被测程序 = 自研产物，与 2026-10-08
    //     续收纳/显式 add 的工程目录白名单同一哲学）；
    //   ② 进程新建 <10 分钟（用户手动打开的应用多已运行较久；拿不到创建时刻
    //     保守不兑底）；
    //   ③ 父进程已死（断链）才兑底——Agent 经 powershell Start-Process / cmd
    //     start 等中间人启动、中间 shell 执行完即退，被测程序主窗口弹出时父
    //     已死，这是要救的场景；父进程活着（无论 explorer 双击、QuickTool/
    //     托盘/计划任务/任何非 explorer 启动器）= 用户主动打开，一律不兑底。
    //     2026-10-16 修：旧口径只豁免「父=explorer.exe」，用户经 QuickTool 打开
    //     HarnessAgent.exe 被误幽灵化（窗口 alpha=1+点击穿透+无任务栏，「消失」
    //     但进程存活，实测 ex=0x80801A0）——收紧为父活即拒（IsParentAlive，
    //     按「父 pid 仍是快照表键」判活，见 CSandboxCore.h 注）。
    if (!g_bSbxAgentActive.load(std::memory_order_relaxed)) {
        return false;   // ⓪ Agent 空闲期永不兑底（用户自己跑程序不收）
    }
    if (m_sProjRoot.isEmpty() || a_dwPid == 0) {
        return false;
    }
    QString sRoot = QDir::fromNativeSeparators(m_sProjRoot).toLower();
    while (sRoot.endsWith(QLatin1Char('/'))) {
        sRoot.chop(1);
    }
    sRoot += QLatin1Char('/');
    const QString sExe = QDir::fromNativeSeparators(sbx::ExePathOfPid(a_dwPid)).toLower();
    if (sExe.isEmpty() || !sExe.startsWith(sRoot)) {
        return false;
    }
    // 父表防陈旧（与 TreePid 同一守卫）：表早于进程创建会把活父判成断链（值查
    //   不到→误兑底），判否前超 500ms 先重建再查。
    // 父表防陈旧（与 TreePid 同一守卫；2026-10-26 同入 m_mtxPidMap 串行化）：
    //   表早于进程创建会把活父判成断链（值查不到→误兑底），判否前重建再查。
    QMutexLocker oMap(&m_mtxPidMap);
    const qint64 iNow = QDateTime::currentMSecsSinceEpoch();
    if (m_oParentMap.isEmpty() || iNow - m_iMapBuiltMs > 500) {
        sbx::BuildParentMap(m_oParentMap, m_oParentCreated);
        m_iMapBuiltMs = iNow;
    }
    if (sbx::IsParentAlive(a_dwPid, m_oParentMap)) {
        return false;   // 父进程活着：用户主动打开（任意启动器），不兑底
    }
    const qint64 iCreated = m_oParentCreated.value(a_dwPid, 0);
    if (iCreated <= 0) {
        return false;   // 创建时刻不可得：保守不兑底
    }
    if (!ParentAgentAttributed(m_oParentMap.value(a_dwPid, 0), iCreated)) {
        return false;   // ④ 父不可归因：用户终端/其他软件启动器，永不兑底
    }
    const qint64 iAgeMs = QDateTime::currentMSecsSinceEpoch() - iCreated;
    return iAgeMs >= 0 && iAgeMs < 10LL * 60 * 1000;
}

bool CSandboxManager::ParentAgentAttributed(DWORD a_dwParentPid,
                                            qint64 a_iChildCreatedMs) const {
    // 2026-11-19 断链兑底父归因（用户实害：从终端启动工程内宿主 exe 被误收纳）：
    //   兑底不再靠「工程内+父死」猜测——直接父 pid 必须在 Agent 出生链上找得到：
    //   活册 m_aAgentBorn（防御性：父活实际到不了兑底），或过期册
    //   m_aAgentBornExited（Agent 经中间 shell 启动被测程序、shell 执行完即退
    //   ——除名时转入过期册，闪退后其被测程序仍可归因，Compositer 链不回归）。
    //   查不到=父是用户终端/其他软件的启动器（从不在册）→拒绝。
    //   a_iChildCreatedMs>0 时校验登记出生时刻不晚于子创建（pid 复用弱防护：
    //   复用极端场景最坏回到旧口径，不劣于现状）。锁序：调用方持 m_mtxPidMap，
    //   此处拿 m_mtxBorn（恒为 pidMap→born，绝不反向嵌套）。
    if (a_dwParentPid == 0) {
        return false;   // 父 pid 不可得（表陈旧等）：不可归因
    }
    QMutexLocker oL(&m_mtxBorn);
    if (m_aAgentBorn.contains(a_dwParentPid)) {
        return true;
    }
    const auto it = m_aAgentBornExited.constFind(a_dwParentPid);
    if (it == m_aAgentBornExited.constEnd()) {
        return false;
    }
    if (a_iChildCreatedMs > 0 && it.value().first > a_iChildCreatedMs) {
        return false;   // 登记时刻晚于子创建：pid 复用嫌疑，不可归因
    }
    return true;
}

// 2026-11-02 %TEMP% 产物兑底（实现见头文件注释；QuickTool 实害链收口）。
bool CSandboxManager::IsTempArtifactPid(DWORD a_dwPid) {
    if (!g_bSbxAgentActive.load(std::memory_order_relaxed) || a_dwPid == 0) {
        return false;   // Agent 空闲期永不兑底（用户自己跑临时程序不收）
    }
    const QString sExe = QDir::fromNativeSeparators(sbx::ExePathOfPid(a_dwPid)).toLower();
    if (sExe.isEmpty()) {
        return false;
    }
    bool bTemp = false;
    const QString sTmp = QDir::fromNativeSeparators(QDir::tempPath()).toLower();
    if (!sTmp.isEmpty() && sExe.startsWith(sTmp)) {
        bTemp = true;
    } else {
        // exe 同级 ~Temperary（v5.1.428 程序临时根）——部分链路副本落这里。
        const QString sAppTmp = QDir::fromNativeSeparators(
            QCoreApplication::applicationDirPath() + QStringLiteral("/~Temperary")).toLower();
        if (sExe.startsWith(sAppTmp)) {
            bTemp = true;
        }
    }
    if (!bTemp) {
        return false;
    }
    // 父死 + 新建 <10 分钟（与 IsProjectTestPid 同守卫：父表防陈旧 + 锁序）。
    QMutexLocker oMap(&m_mtxPidMap);
    const qint64 iNow = QDateTime::currentMSecsSinceEpoch();
    if (m_oParentMap.isEmpty() || iNow - m_iMapBuiltMs > 500) {
        sbx::BuildParentMap(m_oParentMap, m_oParentCreated);
        m_iMapBuiltMs = iNow;
    }
    if (sbx::IsParentAlive(a_dwPid, m_oParentMap)) {
        return false;   // 父活着：用户主动打开（任意启动器），不兑底
    }
    const qint64 iCreated = m_oParentCreated.value(a_dwPid, 0);
    if (iCreated <= 0) {
        return false;   // 创建时刻不可得：保守不兑底
    }
    const qint64 iAgeMs = QDateTime::currentMSecsSinceEpoch() - iCreated;
    return iAgeMs >= 0 && iAgeMs < 10LL * 60 * 1000;
}

bool CSandboxManager::LaunchAut(const QJsonObject& a_oArgs, QString& a_sOut) {
    // sandbox launch <exe> [args...]：主进程亲自启动被测程序并登记手工根——
    //   窗口弹出即收纳（TreePid 命中手工根 + 零宽限直收），不受 Agent shell
    //   中间人断链影响（Compositer 实测 Start-Process 秒退断链漏收的治本通道）。
    QString sExe = QDir::fromNativeSeparators(
        a_oArgs.value(QStringLiteral("exe")).toString().trimmed());
    if (sExe.isEmpty()) {
        a_sOut = QStringLiteral("缺少 exe 参数");
        return false;
    }
    if (!QFileInfo::exists(sExe)) {
        a_sOut = QStringLiteral("exe 不存在：%1").arg(sExe);
        return false;
    }
    if (sbx::IsProtectedAppPath(sExe)) {
        a_sOut = QStringLiteral("系统/公共应用不允许由沙箱启动");
        return false;
    }
    QString sWorkdir = a_oArgs.value(QStringLiteral("workdir")).toString().trimmed();
    if (sWorkdir.isEmpty()) {
        sWorkdir = QFileInfo(sExe).absolutePath();
    }
    const QString sCmdLine = QStringLiteral("\"%1\" %2")
        .arg(QDir::toNativeSeparators(sExe),
             a_oArgs.value(QStringLiteral("args")).toString().trimmed());
    std::vector<wchar_t> vCmd(static_cast<size_t>(sCmdLine.size()) + 1, L'\0');
    sCmdLine.toWCharArray(vCmd.data());
    const std::wstring wsDir = QDir::toNativeSeparators(sWorkdir).toStdWString();
    STARTUPINFOW stSi = {};
    stSi.cb = sizeof(stSi);
    PROCESS_INFORMATION stPi = {};
    if (!CreateProcessW(nullptr, vCmd.data(), nullptr, nullptr, FALSE, 0,
                        nullptr, wsDir.c_str(), &stSi, &stPi)) {
        a_sOut = QStringLiteral("启动失败（GetLastError=%1）").arg(GetLastError());
        return false;
    }
    AddManualRootPid(stPi.dwProcessId);
    CloseHandle(stPi.hThread);   // 句柄即关，防泄露（进程存活不依赖句柄）
    CloseHandle(stPi.hProcess);
    a_sOut = QStringLiteral("已由沙箱代启动 pid=%1（窗口弹出即自动收纳）\n"
                            "查询窗口：sandbox windows；截图：sandbox capture <hwnd>")
                 .arg(stPi.dwProcessId);
    return true;
}

bool CSandboxManager::ConsiderWindow(HWND a_hWnd, bool a_bFinal) {
    // 2026-10-01 跨线程（钩子线程/宽限 lambda）入口：tryLock 短等待；沙箱忙则放弃
    //   本次判定——返回 false 走宽限/扫描兑底，不阻塞调用线程。
    if (!m_mtxState.tryLock(150)) {
        return false;
    }
    const bool bOk = ConsiderWindowImpl(a_hWnd, a_bFinal);
    m_mtxState.unlock();
    return bOk;
}

bool CSandboxManager::ConsiderWindowImpl(HWND a_hWnd, bool a_bFinal) {
    if (!m_stCfg.bEnable || !m_bStarted) {
        return false;   // 停用/已 Shutdown：宽限定时器晚到也不可再收纳
    }
    for (const SEntry& st : std::as_const(m_aEntries)) {
        if (st.h == a_hWnd) {
            return false;   // 已在册
        }
    }
    if (!sbx::IsGhostableShape(a_hWnd)) {
        return false;
    }
    DWORD dwPid = 0;
    GetWindowThreadProcessId(a_hWnd, &dwPid);
    // 2026-10-14 断链兑底（Compositer 实测漏收根因）：Agent 用 powershell
    //   Start-Process / cmd start 等中间人方式启动被测程序时，中间 shell 执行完
    //   立即退出，被测程序主窗口弹出时父进程已死——IsDescendantOf 沿 ppid 爬链
    //   第一跳即断（快照无此 pid），TreePid 判否 → 不收纳，窗口正常可见弹到
    //   用户桌面还抢焦点。兑底：exe 在当前工程根目录内且进程新建 → 视为 Agent
    //   启动的被测工程产物，继续收纳判定（其后仍过豁免登记/系统宿主/保护路径
    //   三道闸，用户经 AutoCode UI 打开的工程内程序照常豁免）。2026-10-16 收紧：
    //   兑底另须父已死（断链）——父活着=用户经 QuickTool/explorer 等任意启动器
    //   主动打开，不兑底（IsProjectTestPid 条件③，修 QuickTool 打开工程产物被
    //   误幽灵化）。
    // 2026-11-20 收纳来源判定（判定顺序/语义与旧实现完全一致，仅额外记录凭何收纳）：
    //   手工根（sandbox launch）→ Agent 进程树 → 工程产物兑底 → 出生登记 →
    //   临时产物。eReason 随条目入册并在审计日志/对话框公示——用户看到窗口消失
    //   时一眼确认被收的是谁（同名 exe 多实例靠全路径+pid 区分）。
    int eReason = kGhostManual;
    if (m_aManualRoots.contains(dwPid)) {
        eReason = kGhostLaunch;   // sandbox launch：主进程亲自 CreateProcess 的手工根
    } else if (TreePid(dwPid)) {
        eReason = kGhostTree;
    } else if (IsProjectTestPid(dwPid)) {
        // 2026-10-14 断链兑底（条件详见上方长注）：工程内+断链+新建+父归因 Agent。
        eReason = kGhostProject;
    } else if (IsAgentBornPid(dwPid)) {
        // 2026-10-26 出生登记兑底：Agent 把被测 exe 拷到工程外（%TEMP%）启动、
        //   中间 shell 退出断链——链活期间已登记（OnBirthScan）则收纳（与树内
        //   同零宽限直收：链在出生时验证过，用户豁免登记不涉及 Agent 后代）。
        eReason = kGhostBorn;
    } else if (IsTempArtifactPid(dwPid)) {
        // 2026-11-02 %TEMP% 产物兑底（四道闸收口）：出生登记漏逮（中间人秒退
        //   <250ms）且 exe 在临时目录——Agent 拷 exe 到 %TEMP%/~Temperary
        //   启动的最后盲区（QuickTool 实害链终点）。
        eReason = kGhostTemp;
    } else {
        return false;
    }
    const bool bProjFallback = (eReason == kGhostProject);
    // 2026.09.26 用户启动豁免（TreePid 之后判定，复用刚刷新的父表）：命中登记根
    //   （自身或其子进程）不收纳——用户在 UI 主动打开的程序要自己用，不是 Agent
    //   的被测对象；幽灵化会让窗口凭空消失，录像还可能（本机硬编缺陷）崩进程。
    //   2026.11.10 用户链持久化豁免：中转根（启动器/cmd）退出后链仍可识别
    //   （历史表）——豁免不再随根退出失效，修「用户程序启动后窗口自动隐形」。
    {
        QMutexLocker oL(&UserRootsMtx());
        PruneUserRoots();
        QList<QPair<DWORD, qint64>> aHist;
        {
            QMutexLocker oH(&UserChainMtx());
            aHist = UserChainHist();
        }
        QMutexLocker oMap(&m_mtxPidMap);   // 2026-10-26 并发写防护（锁序：born内层）
        for (const auto& pr : std::as_const(UserRoots())) {
            if (dwPid == pr.first
                || sbx::IsDescendantOf(dwPid, pr.first, m_oParentMap, m_oParentCreated)) {
                return false;
            }
        }
        if (UserChainHitInMaps(dwPid, QList<QPair<DWORD, qint64>>(), aHist,
                               m_oParentMap, m_oParentCreated)) {
            return false;   // 中转根已退：历史表链识别兜底（活表判定已在上循环）
        }
    }
    if (sbx::IsSystemHostPid(dwPid)) {
        return false;   // 树内系统宿主（explorer 等被 agent shell 打开等极端情形）
    }
    // 2026-10-09 收纳范围收紧：系统/公共应用目录（Windows、Program Files、
    //   WindowsApps）下的 exe 不收纳——树内进程启动它们几乎都是「Agent 打开给
    //   用户看」（浏览器看报告、默认程序看文档/图片）或系统组件，绝非被测工程
    //   程序；自动收纳它们会让用户正在查看的窗口凭空消失（用户实测）。被测程序
    //   = 自研代码产物，都在工程/输出目录；确需测试的特殊场景走显式 add
    //   （AddWindow 同样受保护目录拦截，双保险）。
    if (sbx::IsProtectedAppPath(sbx::ExePathOfPid(dwPid))) {
        return false;
    }
    // 2026-10-08 零闪现收纳：旧逻辑对所有树内窗口一律先排 kGhostGraceMs 宽限期
    //   （为等用户启动豁免登记落地），代价是 Agent 后代窗口每个都先裸奔 1.2 秒
    //   ——回归跑批反复启被测程序时用户桌面反复闪窗（SmartStore 工程实测）。
    //   区分两类：直接父 == 本 AutoCode 进程 = 用户经资源管理器双击/打开方式/
    //   CMD 运行（ShellExecuteEx 由本进程发起，豁免 pid 在其返回后才登记，需要
    //   宽限等待）；链上隔了 runner（cmd/claude/hermes→bash→python→被测程序）
    //   = Agent 后代，豁免登记永不涉及 → 立即收纳。
    const bool bUserLaunchLike =
        (ParentOfPid(dwPid) == GetCurrentProcessId()) || bProjFallback;
    if (!a_bFinal && bUserLaunchLike && m_stCfg.bAutoGhost
            && !m_aManualRoots.contains(dwPid)) {   // launch 登记根：主进程亲自启动，
        // 豁免登记永不涉及，零闪现直收（不走 800ms 宽限）。
        // 800ms：豁免登记在 ShellExecuteExW 返回后立即执行（毫秒级），800 绰绰
        //   有余（旧 1200 过度保守，用户启动的程序也多闪半秒）。
        constexpr int kGhostGraceMs = 800;
        const quintptr hKey = reinterpret_cast<quintptr>(a_hWnd);
        if (!m_aPendingGhosts.contains(hKey)) {
            m_aPendingGhosts.insert(hKey);
            QTimer::singleShot(kGhostGraceMs, this, [this, a_hWnd, hKey]() {
                // 宽限期到：终判（经 ConsiderWindow 拿锁——lambda 在 UI 线程）。
                m_aPendingGhosts.remove(hKey);
                ConsiderWindow(a_hWnd, true);
            });
        }
        return false;   // 宽限中，尚未收纳
    }
    GhostAndTrack(a_hWnd, eReason);
    return true;
}

void CSandboxManager::GhostAndTrack(HWND a_hWnd, int a_eReason) {
    // 2026.09.28 返回收纳成败（旧实现 GhostWindow 失败时静默 return 仍建不了条目，
    //   AddWindow 却恒报成功，--sandbox add 误报「已收纳」）。
    // 2026-10-08 已带标记窗口（跨实例残留，ReadoptProjectWindows 续收纳路径）
    //   GhostWindow 幂等返回 false 是预期——IsGhosted 前提成立则继续登记入册。
    // 2026-10-09 在册查重：Readopt 在 Start 与每次切工程都跑，已入册窗口直接
    //   幂等返回，否则重复入册（GhostedCount 虚高、restore 重复处理）。
    for (const SEntry& st : std::as_const(m_aEntries)) {
        if (st.h == a_hWnd) {
            return;
        }
    }
    if (!sbx::GhostWindow(a_hWnd) && !sbx::IsGhosted(a_hWnd)) {
        return;
    }
    SEntry st;
    st.h = a_hWnd;
    GetWindowThreadProcessId(a_hWnd, &st.dwPid);
    st.sExe = sbx::ExePathOfPid(st.dwPid);
    st.sTitle = sbx::WndTitle(a_hWnd);
    st.iGhostAtMs = QDateTime::currentMSecsSinceEpoch();
    st.eReason = a_eReason;
    if (m_bRecOn && m_stCfg.bEnable) {
        RECT rc = {};
        GetWindowRect(a_hWnd, &rc);
        const int iW = rc.right - rc.left, iH = rc.bottom - rc.top;
        if (iW >= 96 && iH >= 64) {
            st.pRec = StartRecorder(a_hWnd, st.dwPid, st.sExe, &st.sRecPath);
        }
    }
    m_aEntries.append(st);
    // 2026-11-20 收纳审计（sandbox/ghost_captures.log）：收纳无声，用户看到窗口
    //   消失时无从得知被收的是谁——每笔入册留痕（全路径+pid 区分同名实例，
    //   why= 凭何收纳），事后可回溯。与 JanitorKillLog 同风格同目录。
    GhostCaptureLog(st.dwPid, st.sExe, st.sTitle,
                    reinterpret_cast<quintptr>(a_hWnd), GhostReasonText(a_eReason));
    RebuildCacheLocked();
    emit sigChanged();
}

bool CSandboxManager::AddWindow(HWND a_hWnd) {
    // 显式收纳：仅收「确定与 Agent 测试相关」的窗口，不设防的旧实现已废——
    //   Agent 依提示词「不在列表就 add」操作时猜错 hwnd 会把用户正在用的窗口
    //   收走（用户实测「无关窗口凭空消失」）。2026-10-09 出身白名单：
    //   ①带幽灵/曾收纳标记的残留窗口（崩溃/跨实例残留，此前就在沙箱里）；
    //   ②本 AutoCode 进程树内（Agent 启动的进程——自动收纳的漏网补收）；
    //   ③exe 在当前工程目录内（工程产物）；其余一律拒绝。
    //   系统/公共应用目录（Windows、Program Files：浏览器/Office/记事本等
    //   用户正在用的程序）即使带标记也不重收（还原后由用户处置）。
    for (const SEntry& st : std::as_const(m_aEntries)) {
        if (st.h == a_hWnd) {
            return true;
        }
    }
    if (!IsWindow(a_hWnd) || !IsWindowVisible(a_hWnd)
            || GetAncestor(a_hWnd, GA_ROOT) != a_hWnd) {
        return false;
    }
    const bool bMarked = sbx::IsGhosted(a_hWnd) || sbx::HasAdoptMark(a_hWnd);
    DWORD dwPid = 0;
    GetWindowThreadProcessId(a_hWnd, &dwPid);
    const QString sExe = QDir::fromNativeSeparators(sbx::ExePathOfPid(dwPid));
    if (sbx::IsProtectedAppPath(sExe)) {
        return false;   // 系统/公共应用：用户可能正在用，永不收纳
    }
    if (!bMarked) {
        const bool bInTree = TreePid(dwPid);
        QString sRoot = QDir::fromNativeSeparators(m_sProjRoot).toLower();
        if (!sRoot.isEmpty()) {
            while (sRoot.endsWith(QLatin1Char('/'))) {
                sRoot.chop(1);
            }
            sRoot += QLatin1Char('/');
        }
        const bool bInProject = !sRoot.isEmpty()
            && sExe.toLower().startsWith(sRoot);
        if (!bInTree && !bInProject) {
            return false;   // 树外 + 工程外 + 无标记 = 用户自己的窗口，不收
        }
    }
    GhostAndTrack(a_hWnd, kGhostManual);
    // 2026.09.28 收纳成败以在册为准：GhostWindow 失败（改不动样式/已幽灵化等）时
    //   GhostAndTrack 不建条目，不能像旧实现那样恒报成功。
    for (const SEntry& st : std::as_const(m_aEntries)) {
        if (st.h == a_hWnd) {
            return true;
        }
    }
    return false;
}

bool CSandboxManager::RestoreWindowEx(HWND a_hWnd) {
    for (int i = 0; i < m_aEntries.size(); ++i) {
        if (m_aEntries.at(i).h == a_hWnd) {
            StopRecorderOf(i);
            sbx::RestoreWindow(a_hWnd);
            m_aEntries.removeAt(i);
            RebuildCacheLocked();
            emit sigChanged();
            return true;
        }
    }
    return sbx::RestoreWindow(a_hWnd);
}

CSandboxRecorder* CSandboxManager::StartRecorder(HWND a_hWnd, DWORD a_dwPid,
                                                 const QString& a_sExe,
                                                 QString* a_psPathOut) {
    QDir().mkpath(RecordDir());
    // 文件名：<yyyyMMdd_HHmmss>_<exe基名>_<pid>.mp4（非法字符换 _）。
    QString sBase = QFileInfo(a_sExe).completeBaseName();
    if (sBase.isEmpty()) {
        sBase = QStringLiteral("win");
    }
    sBase.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9_\\-\\u4e00-\\u9fff]")),
                  QStringLiteral("_"));
    const QString sPath = QStringLiteral("%1/%2_%3_%4.mp4")
        .arg(RecordDir(),
             QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss")),
             sBase).arg(a_dwPid);
    auto* pRec = new CSandboxRecorder(a_hWnd, m_stCfg.iFps, sPath);
    // 2026-10-01 创建线程可能是线程池（无 Qt 事件循环，deleteLater 永不执行）或钩子
    //   线程（原生消息循环非 Qt）——统一报到管理器线程（UI，有事件循环），
    //   sigFinished→deleteLater 才能被处理；run() 始终在新起线程执行，不受影响。
    pRec->moveToThread(thread());
    if (a_psPathOut != nullptr) {
        *a_psPathOut = sPath;
    }
    connect(pRec, &CSandboxRecorder::sigFinished, this, &CSandboxManager::OnRecFinished);
    connect(pRec, &CSandboxRecorder::sigFinished, pRec, &QObject::deleteLater);
    pRec->start();
    return pRec;
}

void CSandboxManager::StopRecorderOf(int a_iIdx) {
    if (a_iIdx < 0 || a_iIdx >= m_aEntries.size()) {
        return;
    }
    if (CSandboxRecorder* pRec = m_aEntries.at(a_iIdx).pRec) {
        pRec->RequestStop();   // 收尾由 sigFinished → OnRecFinished 统一处理
        m_aEntries[a_iIdx].pRec = nullptr;
    }
}

void CSandboxManager::OnRecFinished() {
    // 录像线程收尾（UI 线程 queued）：tryLock 重建快照（bRecording 归位）；
    //   沙箱忙则跳过——下轮扫描 1.2s 内补上。
    if (m_mtxState.tryLock(50)) {
        RebuildCacheLocked();
        m_mtxState.unlock();
    }
    emit sigChanged();
}

void CSandboxManager::OnSweep() {
    if (!m_stCfg.bEnable) {
        return;
    }
    // ① 补收纳：钩子事件可能丢失（窗口先显示后钩子才装好等），全表扫描兜底。
    // 2026-10-01 tryLock 跳过本轮：沙箱命令在执行（长 UIA/截图）时放弃扫描，
    //   下轮 1.2s 后再来——UI 线程永不阻塞在沙箱状态锁上。
    if (!m_mtxState.tryLock(150)) {
        return;
    }
    struct SEnumCtx { CSandboxManager* pMgr; };
    SEnumCtx stCtx { this };
    EnumWindows([](HWND a_hWnd, LPARAM a_lParam) -> BOOL {
        auto* pCtx = reinterpret_cast<SEnumCtx*>(a_lParam);
        pCtx->pMgr->ConsiderWindowImpl(a_hWnd, false);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&stCtx));
    // ② 条目健康检查：窗口销毁的摘表停录。
    for (int i = m_aEntries.size() - 1; i >= 0; --i) {
        if (!IsWindow(m_aEntries.at(i).h)) {
            StopRecorderOf(i);
            m_aEntries.removeAt(i);
            emit sigChanged();
        }
    }
    RebuildCacheLocked();
    m_mtxState.unlock();
}

QList<CSandboxManager::SRow> CSandboxManager::Rows() const {
    // 2026-10-01 快照读：m_mtxCache 只在赋值/拷贝瞬间持有（绝不长持有），UI 无锁等待。
    QMutexLocker oL(&m_mtxCache);
    return m_aRowsCache;
}

void CSandboxManager::RebuildCacheLocked() {
    // 调用方持 m_mtxState；锁序恒为 m_mtxState → m_mtxCache。
    QList<SRow> aRows;
    for (const SEntry& st : std::as_const(m_aEntries)) {
        SRow stRow;
        stRow.h = st.h;
        stRow.dwPid = st.dwPid;
        stRow.sExe = st.sExe;
        stRow.sTitle = st.sTitle;
        stRow.iGhostAtMs = st.iGhostAtMs;
        stRow.eReason = st.eReason;
        stRow.sRecPath = st.sRecPath;
        stRow.bRecording = (st.pRec != nullptr);
        aRows.append(stRow);
    }
    {
        QMutexLocker oL(&m_mtxCache);
        m_aRowsCache = aRows;
    }
}

// ---------------------------------------------------------------------------
// 命令分派（MCP 工具 / --sandbox CLI 统一入口）
// ---------------------------------------------------------------------------
HWND CSandboxManager::ArgHwnd(const QJsonObject& a_oArgs, bool* a_pbOk) const {
    HWND h = nullptr;
    if (!sbx::ParseHwnd(a_oArgs.value(QStringLiteral("hwnd")).toString(), &h)) {
        // 缺省取唯一在册窗口（agent 常只开一个测试程序）。
        if (m_aEntries.size() == 1) {
            if (a_pbOk != nullptr) *a_pbOk = true;
            return m_aEntries.first().h;
        }
        if (a_pbOk != nullptr) *a_pbOk = false;
        return nullptr;
    }
    if (a_pbOk != nullptr) *a_pbOk = true;
    return h;
}

bool CSandboxManager::Execute(const QString& a_sCmd, const QJsonObject& a_oArgs,
                              QString& a_sOut) {
    // 2026-10-01 阻塞锁入口：供工作线程（主窗口线程池/MTA COM）与 CLI/测试调用；
    //   UI 线程手动操作改走 ExecuteTry（tryLock），永不等长操作。
    QMutexLocker oL(&m_mtxState);
    return ExecuteLocked(a_sCmd, a_oArgs, a_sOut);
}

bool CSandboxManager::ExecuteTry(const QString& a_sCmd, const QJsonObject& a_oArgs,
                                 QString& a_sOut) {
    // UI 线程专用（沙箱对话框手动截图/还原等）：沙箱忙立即回友好提示。
    if (!m_mtxState.tryLock(200)) {
        a_sOut = QStringLiteral("沙箱忙（助手沙箱命令执行中，可能含耗时 UIA/截图），请稍后重试");
        return false;
    }
    const bool bOk = ExecuteLocked(a_sCmd, a_oArgs, a_sOut);
    m_mtxState.unlock();
    return bOk;
}

bool CSandboxManager::ExecuteLocked(const QString& a_sCmd, const QJsonObject& a_oArgs,
                                    QString& a_sOut) {
    // 2026-10-01 阻塞叶子操作无锁化：调用方持 m_mtxState 进入，但 Win32/UIA 叶子
    //   （截图/控件树/同步点击/输入）可能无限阻塞（hung 窗口/输入法钩子）——若持
    //   锁阻塞，后续一切沙箱命令都会饿死在锁上。叶子期间临时解锁（fnLeaf），
    //   完成后重新持锁；hwnd 已在锁内解析为局部变量，不依赖状态。
    auto fnLeaf = [this](auto a_fn) { m_mtxState.unlock(); const auto r = a_fn(); m_mtxState.lock(); return r; };
    const QString sCmd = a_sCmd.toLower();
    a_sOut.clear();
    // 2026-11-02 Agent 运行态联动（宿主起停助手/任务时通知）：置位/清位
    //   物理输入拦截生效位（与 cfg.bBlockSynth 相与）。
    if (sCmd == QStringLiteral("agent_active")) {
        m_bAgentActive = a_oArgs.value(QStringLiteral("on")).toBool(true);
        g_bSbxAgentActive.store(m_bAgentActive, std::memory_order_relaxed);
        g_bEatSynth.store(m_stCfg.bBlockSynth && m_bAgentActive && m_stCfg.bEnable,
                          std::memory_order_relaxed);
        a_sOut = QStringLiteral("物理输入拦截：%1（Agent %2，累计吞 %3）")
                     .arg(g_bEatSynth.load() ? QStringLiteral("生效") : QStringLiteral("停用"),
                          m_bAgentActive ? QStringLiteral("运行中") : QStringLiteral("空闲"))
                     .arg(g_uEatCount.load());
        return true;
    }
    if (sCmd == QStringLiteral("status")) {
        a_sOut = QStringLiteral("沙箱：%1｜自动收纳：%2｜录像：%3（帧率 %4）｜在册窗口 %5 个\n录像目录：%6")
            .arg(m_stCfg.bEnable ? QStringLiteral("启用") : QStringLiteral("停用"))
            .arg(m_stCfg.bAutoGhost ? QStringLiteral("开") : QStringLiteral("关"))
            .arg(m_bRecOn ? QStringLiteral("开") : QStringLiteral("关"))
            .arg(m_stCfg.iFps).arg(m_aEntries.size()).arg(RecordDir());
        return true;
    }
    if (!m_stCfg.bEnable && sCmd != QStringLiteral("restore_all")) {
        a_sOut = QStringLiteral("沙箱未启用（功能→设置→测试沙箱）");
        return false;
    }
    if (sCmd == QStringLiteral("windows")) {
        if (m_aEntries.isEmpty()) {
            a_sOut = QStringLiteral("（沙箱暂无窗口）");
            return true;
        }
        for (const SEntry& st : m_aEntries) {
            RECT rc = {};
            GetWindowRect(st.h, &rc);
            a_sOut += QStringLiteral("hwnd=0x%1 pid=%2 %3x%4 \"%5\" %6%7\n")
                .arg(reinterpret_cast<quintptr>(st.h), 0, 16)
                .arg(st.dwPid).arg(rc.right - rc.left).arg(rc.bottom - rc.top)
                .arg(st.sTitle, QFileInfo(st.sExe).fileName())
                .arg(st.pRec != nullptr ? QStringLiteral("  [录屏中]")
                                        : QStringLiteral("  [未录屏]"));
        }
        return true;
    }
    if (sCmd == QStringLiteral("record_on") || sCmd == QStringLiteral("record_off")) {
        m_bRecOn = (sCmd == QLatin1String("record_on"));
        a_sOut = QStringLiteral("沙箱录像已%1").arg(m_bRecOn ? QStringLiteral("开启")
                                                             : QStringLiteral("关闭"));
        return true;
    }
    if (sCmd == QStringLiteral("restore_all")) {
        int iN = 0;
        while (!m_aEntries.isEmpty()) {
            RestoreWindowEx(m_aEntries.first().h);
            ++iN;
        }
        iN += sbx::RestoreAllMarked();
        a_sOut = QStringLiteral("已还原 %1 个窗口").arg(iN);
        return true;
    }
    if (sCmd == QStringLiteral("launch")) {
        return LaunchAut(a_oArgs, a_sOut);
    }
    // —— 需要 hwnd 的命令 ——
    bool bHOk = false;
    const HWND h = ArgHwnd(a_oArgs, &bHOk);
    if (!bHOk || h == nullptr || !IsWindow(h)) {
        a_sOut = QStringLiteral("无效 hwnd（先 --sandbox windows 查询）");
        return false;
    }
    if (sCmd == QStringLiteral("capture")) {
        const QImage img = fnLeaf([&]() { return sbx::CaptureWindow(h); });
        if (img.isNull() || img.width() <= 0) {
            a_sOut = QStringLiteral("截图失败");
            return false;
        }
        QDir().mkpath(ShotDir());
        QString sPath = a_oArgs.value(QStringLiteral("path")).toString();
        if (sPath.isEmpty()) {
            sPath = QStringLiteral("%1/cap_%2.png").arg(ShotDir())
                .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmsszzz")));
        }
        if (!img.save(sPath, "PNG")) {
            a_sOut = QStringLiteral("截图保存失败：%1").arg(sPath);
            return false;
        }
        a_sOut = QDir::toNativeSeparators(sPath);
        return true;
    }
    if (sCmd == QStringLiteral("click")) {
        const int iX = a_oArgs.value(QStringLiteral("x")).toInt();
        const int iY = a_oArgs.value(QStringLiteral("y")).toInt();
        const bool bDbl = a_oArgs.value(QStringLiteral("dbl")).toBool();
        const bool bRight = a_oArgs.value(QStringLiteral("right")).toBool();
        const bool bOk = fnLeaf([&]() { return sbx::ClickWindow(h, iX, iY, bDbl, bRight); });
        a_sOut = bOk ? QStringLiteral("已点击 (%1,%2)%3%4").arg(iX).arg(iY)
                         .arg(bDbl ? QStringLiteral(" 双击") : QString())
                         .arg(bRight ? QStringLiteral(" 右键") : QString())
                   : QStringLiteral("点击失败（窗口无效）");
        if (bOk) {
            for (const SEntry& st : std::as_const(m_aEntries)) {
                if (st.h == h && st.pRec != nullptr) {
                    st.pRec->SetClickMarker(iX, iY);
                }
            }
        }
        return bOk;
    }
    if (sCmd == QStringLiteral("hclick")) {
        // 2026-11-02 宿主代发硬件级点击（只认硬件输入的程序专用：QuickTool 任务栏
        //   实测消息级点击假阳性）。Agent 自己发 SendInput 会被物理拦截吞掉；
        //   本命令在「临时关拦截窗口」内代发——关拦→移光标→mouse_event→事件流过
        //   钩子→恢复原拦截态。窗口总时长约 250ms（点击 100ms + 过钩子 150ms），
        //   Agent 恰在窗口期自发输入的概率极低且仅单次，可接受。
        const int iX = a_oArgs.value(QStringLiteral("x")).toInt();
        const int iY = a_oArgs.value(QStringLiteral("y")).toInt();
        const bool bDbl = a_oArgs.value(QStringLiteral("dbl")).toBool();
        const bool bRight = a_oArgs.value(QStringLiteral("right")).toBool();
        // 客户区坐标 → 屏幕坐标（与 click 同口径）
        POINT stPt = { iX, iY };
        const bool bOk = fnLeaf([&]() {
            if (!ClientToScreen(h, &stPt)) {
                return false;
            }
            const bool bPrev = g_bEatSynth.exchange(false);   // 关拦截窗口
            SetCursorPos(stPt.x, stPt.y);
            Sleep(60);
            const DWORD dwDown = bRight ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_LEFTDOWN;
            const DWORD dwUp   = bRight ? MOUSEEVENTF_RIGHTUP   : MOUSEEVENTF_LEFTUP;
            mouse_event(dwDown, 0, 0, 0, 0);
            Sleep(40);
            mouse_event(dwUp, 0, 0, 0, 0);
            if (bDbl) {   // 双击 = 同位置再来一轮（间隔小于系统双击阈值）
                Sleep(40);
                mouse_event(dwDown, 0, 0, 0, 0);
                Sleep(40);
                mouse_event(dwUp, 0, 0, 0, 0);
            }
            Sleep(150);   // 等事件流过低级钩子再恢复拦截（免吞掉自己）
            g_bEatSynth.store(bPrev);
            return true;
        });
        a_sOut = bOk ? QStringLiteral("已硬件点击 (%1,%2)%3%4（宿主代发）").arg(iX).arg(iY)
                         .arg(bDbl ? QStringLiteral(" 双击") : QString())
                         .arg(bRight ? QStringLiteral(" 右键") : QString())
                   : QStringLiteral("硬件点击失败（窗口无效）");
        if (bOk) {
            for (const SEntry& st : std::as_const(m_aEntries)) {
                if (st.h == h && st.pRec != nullptr) {
                    st.pRec->SetClickMarker(iX, iY);
                }
            }
        }
        return bOk;
    }
    if (sCmd == QStringLiteral("drag")) {
        const bool bOk = fnLeaf([&]() {
            return sbx::DragWindow(h,
            a_oArgs.value(QStringLiteral("x1")).toInt(),
            a_oArgs.value(QStringLiteral("y1")).toInt(),
            a_oArgs.value(QStringLiteral("x2")).toInt(),
            a_oArgs.value(QStringLiteral("y2")).toInt(),
            qMax(50, a_oArgs.value(QStringLiteral("ms")).toInt(200)));
        });
        a_sOut = bOk ? QStringLiteral("已拖拽") : QStringLiteral("拖拽失败");
        return bOk;
    }
    if (sCmd == QStringLiteral("type")) {
        const bool bOk = fnLeaf([&]() { return sbx::TypeText(h, a_oArgs.value(QStringLiteral("text")).toString()); });
        a_sOut = bOk ? QStringLiteral("已输入文本") : QStringLiteral("输入失败（窗口无效）");
        return bOk;
    }
    if (sCmd == QStringLiteral("keys")) {
        const bool bOk = fnLeaf([&]() { return sbx::SendKeys(h, a_oArgs.value(QStringLiteral("keys")).toString()); });
        a_sOut = bOk ? QStringLiteral("已发送按键") : QStringLiteral("按键序列无法解析（如 ctrl+s）");
        return bOk;
    }
    if (sCmd == QStringLiteral("command")) {
        const bool bOk = fnLeaf([&]() { return sbx::SendWmCommand(h, a_oArgs.value(QStringLiteral("cmd")).toInt()); });
        a_sOut = bOk ? QStringLiteral("已发 WM_COMMAND") : QStringLiteral("发送失败");
        return bOk;
    }
    if (sCmd == QStringLiteral("button")) {
        const bool bOk = fnLeaf([&]() { return sbx::ClickButton(h); });
        a_sOut = bOk ? QStringLiteral("已发 BM_CLICK") : QStringLiteral("发送失败");
        return bOk;
    }
    if (sCmd == QStringLiteral("tree")) {
        a_sOut = fnLeaf([&]() { return sbx::DumpUiTree(h); });
        return true;
    }
    if (sCmd == QStringLiteral("add")) {
        const bool bOk = AddWindow(h);
        a_sOut = bOk ? QStringLiteral("已收纳") : QStringLiteral("收纳失败（形状/已收纳）");
        return bOk;
    }
    if (sCmd == QStringLiteral("restore")) {
        const bool bOk = RestoreWindowEx(h);
        a_sOut = bOk ? QStringLiteral("已还原（窗口恢复可见）")
                     : QStringLiteral("还原失败（非沙箱窗口）");
        return bOk;
    }
    if (sCmd == QStringLiteral("close")) {
        for (int i = 0; i < m_aEntries.size(); ++i) {
            if (m_aEntries.at(i).h == h) {
                StopRecorderOf(i);
                PostMessageW(h, WM_CLOSE, 0, 0);
                a_sOut = QStringLiteral("已发送关闭");
                return true;
            }
        }
        PostMessageW(h, WM_CLOSE, 0, 0);
        a_sOut = QStringLiteral("已发送关闭（非在册窗口）");
        return true;
    }
    a_sOut = QStringLiteral("未知沙箱命令：%1").arg(sCmd);
    return false;
}
