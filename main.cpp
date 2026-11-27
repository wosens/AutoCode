#include <QApplication>
#include <QCoreApplication>
#include <QDir>
#include <QFont>
#include <QMessageBox>   // 2026-10-31 启动 Low 完整性自检告警（部署标签竞态）
#include <QProcess>      // 2026-11-26 pi 会话正本每日自动备份（detached robocopy）
#include <QDate>
#include <vector>
#include <QIcon>
#include <cstring>

#include "ui/CMainWindow.h"
#include "ui/CAppStyle.h"   // 2026.10.16 菜单图标列 20px 代理样式
#include "agent/CMcpAskServer.h"
#include "core/CCrashDump.h"
#include "core/CFatalWitness.h"   // 2026.10.28 qFatal 见证：fastfail 零痕迹死亡的唯一遗言（静默退出排查与加固方案）
#include "sandbox/SandboxCli.h"      // 2026-11-01 沙箱动态库化：CLI 解析拆出（exe 子进程模式不加载沙箱 dll）
#include <windows.h>   // v2.2.146 诊断模式 ExitProcess 直退（析构拆序段错误兑底）
#include <aclapi.h>     // 2026-11-19 SetNamedSecurityInfoW：Low→Medium 提标签自修（守卫桥自愈）
#include "ui/CSettingsDialog.h"
#include "ui/CRecentProjectsDialog.h"   // 2026.10.09 启动界面（launcher 模式）
#include "project/CProjectManager.h"
#include "core/CTempPaths.h"   // 2026.10.28 临时文件统一根 exe同级~Temperary（启动清扫）
#include "core/CShellRecent.h"   // 2026-11-27 Windows 最近文档/任务栏跳转列表集成
#include "core/COrchConfig.h"   // 2026-10-14 任务编排配置（启动加载+动态阶段注册）
#include <QTabWidget>
#include <QTreeWidget>
#include <QLabel>
#include <QFile>
#include <QHeaderView>   // 2026.09.11 --diag-settings 转储列宽/resize mode
#include <QProcess>      // 2026-11-03 Low 完整性自检自动重启自愈
#include <QTextStream>
#include <QLocalSocket>   // 2026-09-12 --ask 弹窗确认（手工审批全后端通道）
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QElapsedTimer>
#include <QDialog>       // 2026-11-19 Low 完整性守卫桥自愈（等待交接对话框）
#include <QVBoxLayout>
#include <QProgressBar>
#include <QTimer>
#include <QDateTime>
#include <QFileInfo>
#include <iostream>

// 2026.09.09 v2.2.146 诊断模式（隐藏，不进帮助）：--diag-settings [工程目录 [任务id]]
//   用真实 CProjectManager（+可选任务级配置覆盖）构造设置对话框，转储标题/Tab 页/
//   模型表行数/顶全部件到 <exe>\dump\settings_diag.txt 并截图 settings_diag.png
//   （不 exec，构造完即退）。用户报「设置里多了个 tab/模型清空」的实机复现工具。
static int RunSettingsDiag(int argc, char* argv[]) {
    QApplication app(argc, argv);
    const QString sProj = (argc >= 3) ? QString::fromLocal8Bit(argv[2]) : QString();
    const QString sTask = (argc >= 4) ? QString::fromLocal8Bit(argv[3]) : QString();
    CProjectManager stPm;
    if (!sProj.isEmpty()) {
        stPm.Open(sProj);
    }
    if (!sTask.isEmpty()) {
        stPm.SetTaskConfigOverlay(sTask);
    }
    CSettingsDialog stDlg(&stPm, nullptr, {}, sTask.isEmpty() ? QString() : sTask);
    QString sOut;
    QTextStream ts(&sOut);
    ts << "title: " << stDlg.windowTitle() << "\n";
    ts << "overlay: " << (stPm.TaskConfigOverlayActive() ? stPm.TaskConfigFile() : "(off)") << "\n";
    if (auto* pTabs = stDlg.findChild<QTabWidget*>()) {
        ts << "tabs(" << pTabs->count() << "): ";
        for (int i = 0; i < pTabs->count(); ++i) {
            ts << "[" << pTabs->tabText(i) << "] ";
        }
        ts << "\n";
    }
    ts << "PiModels=" << stDlg.PiModels().size()
       << " DshModels=" << stDlg.DshModels().size()
       << " CodexModels=" << stDlg.CodexModels().size()
       << " HermesModels=" << stDlg.HermesModels().size() << "\n";
    const auto aTrees = stDlg.findChildren<QTreeWidget*>();
    for (QTreeWidget* pTree : aTrees) {
        ts << "tree: rows=" << pTree->topLevelItemCount()
           << " headers=" << pTree->headerItem()->text(0)
           << " visible=" << pTree->isVisible();
        // 2026.09.11 模型表列宽可调诊断：逐列转储 resize mode + 实际宽度
        //   （全列应为 Interactive、末列 stretch；宽度即持久化恢复后的值）。
        ts << " modes=";
        for (int i = 0; i < pTree->columnCount(); ++i) {
            ts << (i > 0 ? "," : QString())
               << int(pTree->header()->sectionResizeMode(i));
        }
        ts << " widths=";
        for (int i = 0; i < pTree->columnCount(); ++i) {
            ts << (i > 0 ? "," : QString()) << pTree->columnWidth(i);
        }
        ts << " stretchLast=" << pTree->header()->stretchLastSection();
        ts << " parentChain=";
        for (QWidget* pW = pTree->parentWidget(); pW != nullptr; pW = pW->parentWidget()) {
            QString sName = pW->objectName();
            QString sCls = pW->metaObject()->className();
            if (auto* pTabW = qobject_cast<QTabWidget*>(pW)) {
                sName = QStringLiteral("tab:%1").arg(pTabW->tabText(
                    pTabW->indexOf(pTree->parentWidget() == pTabW
                        ? pTree : qobject_cast<QWidget*>(pTree->parent()))));
            }
            ts << sCls << "(" << sName << ") <- ";
        }
        ts << "\n";
    }
    const auto aAllTabs = stDlg.findChildren<QTabWidget*>();
    ts << "QTabWidget count: " << aAllTabs.size() << "\n";
    for (QTabWidget* pTabW : aAllTabs) {
        ts << "  tabwidget tabs:";
        for (int i = 0; i < pTabW->count(); ++i) {
            ts << " [" << pTabW->tabText(i) << "]";
        }
        ts << "\n";
    }
    // 顶层布局首件（找神秘 tab/提示条）
    const auto aLabels = stDlg.findChildren<QLabel*>();
    for (QLabel* pLbl : aLabels) {
        const QString sTxt = pLbl->text();
        if (!sTxt.isEmpty() && (sTxt.contains(QLatin1String("任务"))
                                || sTxt.contains(QLatin1String("◆")))) {
            ts << "label: " << sTxt.left(80) << "\n";
        }
    }
    QDir().mkpath(QCoreApplication::applicationDirPath() + "/dump");
    const QString sBase = QCoreApplication::applicationDirPath() + "/dump/settings_diag";
    QFile fTxt(sBase + ".txt");
    fTxt.open(QIODevice::WriteOnly | QIODevice::Truncate);
    fTxt.write(sOut.toUtf8());
    fTxt.close();
    stDlg.resize(980, 700);
    stDlg.grab().save(sBase + ".png");
    fTxt.flush();
    // 诊断模式直退（栈上 CProjectManager 的后台线程/静态 runner 拆序在 main 尾声
    //   有确定性段错误——诊断只取控件树与截图，不走完整析构）。
    ::ExitProcess(0);
    return 0;
}

// 2026-09-12 --ask 弹窗确认模式（实现说明见 main() 内分派处注释）。
//   协议同 CMcpAskServer::HandleAskUser：一行 JSON {type:ask,question,options}\n 发到
//   AUTOCODE_ASK_PIPE 指向的主实例 QLocalServer，同步等 {type:answer|cancel}\n 回行
//   （500ms 轮询累计超时）。stdout 只写结果文本（UTF-8），诊断走 stderr。
static int RunAskMode(int argc, char* argv[]) {
    QCoreApplication app(argc, argv);   // 仅用 QLocalSocket，无控件（弹窗在主实例）
    const QStringList aArgs = app.arguments();   // Qt 经 GetCommandLineW 解码，中文安全
    if (aArgs.size() < 4) {
        std::cout << "[提问服务不可用：用法 AutoCode.exe --ask <超时秒> <问题文本>]\n";
        return 4;
    }
    bool bOk = false;
    const int iTimeoutSec = aArgs.at(2).toInt(&bOk);
    if (!bOk || iTimeoutSec <= 0 || iTimeoutSec > 24 * 3600) {
        std::cout << "[提问服务不可用：非法超时秒数]\n";
        return 4;
    }
    // 2026-11-11 宿主保护确认（AutoCodeGuard 扩展通道）：`--ask <秒> --options 允许,拒绝 <问题>`
    //   可选选项列表（逗号分隔）——非空时 CAskUserDialog 弹单选按钮，回答即选项文本
    //   （机器可精确判定，不靠自由文本模糊匹配）；无 --options 维持自由输入不变。
    int iQStart = 3;
    QStringList aOptions;
    if (aArgs.size() > 5 && aArgs.at(3) == QStringLiteral("--options")) {
        aOptions = aArgs.at(4).split(QLatin1Char(','), Qt::SkipEmptyParts);
        iQStart = 5;
    }
    const QString sQuestion = aArgs.mid(iQStart).join(QLatin1Char(' '));
    if (sQuestion.trimmed().isEmpty()) {
        std::cout << "[提问服务不可用：问题文本为空]\n";
        return 4;
    }
    const QString sPipe = qEnvironmentVariable("AUTOCODE_ASK_PIPE");
    if (sPipe.isEmpty()) {
        std::cout << "[提问服务不可用：未配置 AUTOCODE_ASK_PIPE（须在 AutoCode 的助手进程链内运行）]\n";
        return 4;
    }
    QLocalSocket sock;
    sock.connectToServer(sPipe);
    if (!sock.waitForConnected(3000)) {
        std::cout << "[提问服务不可用：无法连接 AutoCode 主窗口（可能已关闭）]\n";
        return 4;
    }
    QJsonObject oAsk;
    oAsk.insert(QStringLiteral("type"), QStringLiteral("ask"));
    oAsk.insert(QStringLiteral("question"), sQuestion);
    QJsonArray aOptArr;
    for (const QString& sOpt : aOptions) {
        aOptArr.append(sOpt.trimmed());
    }
    oAsk.insert(QStringLiteral("options"), aOptArr);
    sock.write(QJsonDocument(oAsk).toJson(QJsonDocument::Compact) + '\n');
    if (!sock.waitForBytesWritten(3000)) {
        std::cout << "[提问服务不可用：发送提问失败]\n";
        return 4;
    }
    // 同步等答复（口径同 CMcpAskServer：500ms 轮询累计超时）
    QElapsedTimer t;
    t.start();
    QString sReply;
    bool bGot = false;
    bool bCancelled = false;
    while (!bGot && t.elapsed() < qint64(iTimeoutSec) * 1000) {
        if (sock.state() == QLocalSocket::UnconnectedState && sock.bytesAvailable() == 0) {
            break;   // 主窗口主动断开
        }
        while (sock.canReadLine()) {
            const QByteArray aLine = sock.readLine().trimmed();
            if (aLine.isEmpty()) {
                continue;
            }
            const QJsonDocument stDoc = QJsonDocument::fromJson(aLine);
            if (!stDoc.isObject()) {
                continue;
            }
            const QJsonObject o = stDoc.object();
            const QString sType = o.value(QStringLiteral("type")).toString();
            if (sType == QStringLiteral("answer")) {
                sReply = o.value(QStringLiteral("text")).toString();
                bGot = true;
                break;
            }
            if (sType == QStringLiteral("cancel")) {
                bCancelled = true;
                bGot = true;
                break;
            }
        }
        if (bGot) {
            break;
        }
        sock.waitForReadyRead(500);
    }
    sock.disconnectFromServer();
    if (sock.state() != QLocalSocket::UnconnectedState) {
        sock.waitForDisconnected(1000);
    }
    if (bCancelled) {
        std::cout << "[用户未确认（取消/关闭弹窗）]\n";
        return 2;
    }
    if (!bGot) {
        std::cout << "[等待用户确认超时（" << iTimeoutSec << " 秒）]\n";
        return 3;
    }
    std::cout << "用户已答复：" << sReply.toUtf8().toStdString() << "\n";
    return 0;
}

// 2026-09-26 --sandbox 沙箱命令模式（内置测试沙箱，全后端通用入口）。
//   Agent 经 Bash 运行："<AutoCode.exe 全路径>" --sandbox <cmd> [参数...]，本进程经
//   AUTOCODE_ASK_PIPE 连到所属主实例，转发 {type:sbx,cmd,args} 并同步等
//   {type:sbxres,ok,text} 回行（200ms 轮询累计超时 180s）。结果文本写 stdout（UTF-8），
//   退出码 0=成功 / 1=失败 / 4=服务不可用/用法错误。子命令与参数解析见
//   sbx::ParseCli（windows/status/capture/click/drag/type/keys/command/button/
//   tree/add/restore/restore-all/close/record_on/record_off）。
static int RunSandboxMode(int argc, char* argv[]) {
    QCoreApplication app(argc, argv);   // 仅 QLocalSocket，无控件（操作在主实例）
    const QStringList aArgs = app.arguments();   // Qt 经 GetCommandLineW 解码，中文安全
    QString sCmd;
    QJsonObject oArgs;
    if (!sbx::ParseCli(aArgs, &sCmd, &oArgs)) {
        std::cout << "[沙箱不可用：用法 AutoCode.exe --sandbox <命令> [参数]，命令集 "
                     "launch/windows/status/capture/click/drag/type/keys/command/button/tree/"
                     "add/restore/restore-all/close/record_on/record_off]\n";
        return 4;
    }
    const QString sPipe = qEnvironmentVariable("AUTOCODE_ASK_PIPE");
    if (sPipe.isEmpty()) {
        std::cout << "[沙箱不可用：未配置 AUTOCODE_ASK_PIPE（须在 AutoCode 的助手进程链内运行）]\n";
        return 4;
    }
    QLocalSocket sock;
    sock.connectToServer(sPipe);
    if (!sock.waitForConnected(3000)) {
        std::cout << "[沙箱不可用：无法连接主窗口]\n";
        return 4;
    }
    QJsonObject oReq;
    oReq.insert(QStringLiteral("type"), QStringLiteral("sbx"));
    oReq.insert(QStringLiteral("cmd"), sCmd);
    oReq.insert(QStringLiteral("args"), oArgs);
    sock.write(QJsonDocument(oReq).toJson(QJsonDocument::Compact) + "\n");
    if (!sock.waitForBytesWritten(3000)) {
        std::cout << "[沙箱不可用：发送命令失败]\n";
        return 4;
    }
    QElapsedTimer t;
    t.start();
    bool bGot = false, bOk = false;
    QString sText;
    while (!bGot && t.elapsed() < 180000) {
        if (sock.state() == QLocalSocket::UnconnectedState && sock.bytesAvailable() == 0) {
            break;
        }
        while (sock.canReadLine()) {
            const QByteArray aLine = sock.readLine().trimmed();
            if (aLine.isEmpty()) {
                continue;
            }
            const QJsonDocument stDoc = QJsonDocument::fromJson(aLine);
            if (!stDoc.isObject()) {
                continue;
            }
            const QJsonObject o = stDoc.object();
            if (o.value(QStringLiteral("type")).toString() == QStringLiteral("sbxres")) {
                bOk = o.value(QStringLiteral("ok")).toBool();
                sText = o.value(QStringLiteral("text")).toString();
                bGot = true;
                break;
            }
        }
        if (bGot) {
            break;
        }
        sock.waitForReadyRead(200);
    }
    sock.disconnectFromServer();
    if (!bGot) {
        std::cout << "[沙箱命令超时未响应]\n";
        return 4;
    }
    std::cout << sText.toUtf8().toStdString() << "\n";
    return bOk ? 0 : 1;
}

// ==================== 2026-11-19 Low 完整性自愈 v2（守卫桥） ====================
// 实测结论（build/ilprobe 对照实验，2026-11-19）：
//   ① 子进程 IL = min(父进程 IL, exe 标签)——Low 进程重启自己永远仍 Low，
//      旧版（2026-11-03）QProcess 自动重启自愈因此完全无效（用户实报「自动
//      重启后未恢复」）；runas /trustlevel:0x20000 从 Low 拉起的子进程同样仍 Low。
//   ② Low 进程可把自己 exe 的标签 Low→Medium（目标当前标签 ≤ 进程 IL 允许
//      打开改写；提标签只需 WRITE_OWNER，部署机用户直授 (I)(F) 成立）——
//      自修复无需等守卫 5 分钟拍点。
//   ③ Low 进程可 schtasks /run 触发计划任务 AutoCodeExeLabelGuard（Medium
//      上下文）——守卫是唯一可用的 Medium 跳板。
// 自愈链：自修标签 → 写 .autodev\relaunch_request.txt → schtasks 立即触发
//   守卫 → 守卫 Job7 以 Medium 拉起新实例（--il-relaunch=<id>）→ 新实例落笔
//   done → 旧实例退出。守卫缺失/超时 → 告警（标签已自修，直接重启即可）。

// 守卫桥根：exe 目录上一级的 .autodev（Execute* 部署布局）；无则本机无守卫。
static QString IlGuardAutodevDir()
{
    const QString sRoot = QDir(
        QCoreApplication::applicationDirPath() + QStringLiteral("/..")).absolutePath();
    const QString sAutodev = sRoot + QStringLiteral("/.autodev");
    return QFileInfo(sAutodev).isDir() ? sAutodev : QString();
}

// Low→Medium 提标签（实测 Low 进程可改自己 exe 的标签）。失败静默——守卫
//   Job1 同拍兜底，且自愈拉起发生在守卫 Job1 之后，标签必然已是 Medium。
static void IlFixExeLabelToMedium(const QString& a_sExe)
{
    PSID pSid = nullptr;
    SID_IDENTIFIER_AUTHORITY stAuth = SECURITY_MANDATORY_LABEL_AUTHORITY;
    if (!AllocateAndInitializeSid(&stAuth, 1, SECURITY_MANDATORY_MEDIUM_RID,
                                  0, 0, 0, 0, 0, 0, 0, &pSid)) {
        return;
    }
    SetNamedSecurityInfoW((LPWSTR)a_sExe.utf16(), SE_FILE_OBJECT,
                          LABEL_SECURITY_INFORMATION,
                          nullptr, nullptr, nullptr, (PACL)pSid);   // 标签 SID 走 Sacl 位
    FreeSid(pSid);
}

// 交接落笔：--il-relaunch=<id> 实例启动即写 done 标记，等待中的旧实例见即
//   退出。Medium 新实例随后按正常流程走启动页。
static void IlWriteHandoffDone(const QString& a_sId)
{
    const QString sAutodev = IlGuardAutodevDir();
    if (sAutodev.isEmpty() || a_sId.isEmpty()) {
        return;
    }
    QFile fDone(sAutodev + QStringLiteral("/relaunch_done_") + a_sId
                + QStringLiteral(".txt"));
    if (fDone.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        fDone.write(QByteArray::number(QCoreApplication::applicationPid()));
        fDone.close();
    }
}

// 守卫桥重启 + 等待交接。返回 true = 新 Medium 实例已接手（调用方 return 0）。
static bool IlGuardRelaunchAndWait(QStringList a_aArgs)
{
    const QString sAutodev = IlGuardAutodevDir();
    if (sAutodev.isEmpty()) {
        return false;   // 非守卫部署机（用户机不存在 Low 部署场景）
    }
    const QString sExe = QCoreApplication::applicationFilePath();
    const QString sId = QString::number(QDateTime::currentMSecsSinceEpoch())
                        + QLatin1Char('_')
                        + QString::number(QCoreApplication::applicationPid());
    // 请求行：id / exe / arg1 / ...（TAB 分隔；守卫整文件处理一次后删除，回滚按 id 摘行）。
    // 摘除历史 --il-relaunch 标记，防守卫多次接力时 id 混叠。
    for (int i = a_aArgs.size() - 1; i >= 0; --i) {
        if (a_aArgs.at(i).startsWith(QStringLiteral("--il-relaunch"))) {
            a_aArgs.removeAt(i);
        }
    }
    QStringList aFields = a_aArgs;
    aFields.prepend(sExe);
    aFields.prepend(sId);
    aFields.append(QStringLiteral("--il-relaunch=") + sId);
    const QString sReqPath = sAutodev + QStringLiteral("/relaunch_request.txt");
    {
        QFile fReq(sReqPath);
        if (!fReq.open(QIODevice::Append | QIODevice::Text)) {
            return false;   // .autodev 不可写：按无守卫处理
        }
        fReq.write((aFields.join(QLatin1Char('\t'))
                    + QStringLiteral("\n")).toUtf8());
        fReq.close();
    }
    // 回滚：超时/失败摘掉自己的请求行，防守卫后续拍点意外拉起多余实例
    auto fnRollback = [&sReqPath, &sId]() {
        QFile fReq(sReqPath);
        if (!fReq.open(QIODevice::ReadOnly)) {
            return;
        }
        const QByteArray aAll = fReq.readAll();
        fReq.close();
        QByteArray aKeep;
        for (const QByteArray& aLn : aAll.split('\n')) {
            const QByteArray aTrim = aLn.trimmed();
            if (aTrim.isEmpty()) {
                continue;
            }
            const int iTab = aTrim.indexOf('\t');
            if (iTab > 0 && aTrim.left(iTab) == sId.toUtf8()) {
                continue;
            }
            aKeep += aLn + '\n';
        }
        if (fReq.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            fReq.write(aKeep);
            fReq.close();
        }
    };
    // 触发守卫（实测 Low 进程可成功触发）。失败最常见原因是任务恰在拍点
    //   运行中（5 分钟一次、单次十余秒）——等待窗里每 10 秒重试，拍点
    //   一结束即成功；done 到手即退出。
    QProcess stTrig;
    stTrig.setCreateProcessArgumentsModifier(
        [](QProcess::CreateProcessArguments* a_pArgs) {
            a_pArgs->flags |= CREATE_NO_WINDOW;   // 不闪黑窗
        });
    auto fnTrigger = [&stTrig]() {
        if (stTrig.state() != QProcess::NotRunning) {
            return;
        }
        stTrig.start(QStringLiteral("schtasks"),
                     { QStringLiteral("/run"), QStringLiteral("/tn"),
                       QStringLiteral("AutoCodeExeLabelGuard") });
        stTrig.waitForFinished(15000);
    };
    fnTrigger();
    QElapsedTimer tmSinceTrig;
    tmSinceTrig.start();
    // 等待新实例落笔 done（重启桥已前置到守卫最顶部，实测全程 ~5-9 秒；
    //   90 秒兜底，可点右上角 X 放弃）
    QDialog stWait;
    stWait.setWindowTitle(QStringLiteral("AutoCode 正在恢复程序完整性"));
    stWait.setFixedSize(520, 150);
    QVBoxLayout stLay(&stWait);
    QLabel stLbl(QStringLiteral("本次以 Low 完整性启动（exe 标签竞态，或启动它的"
                                "程序自身处于 Low 完整性）。\n已自动修复 exe "
                                "标签，正在通过标签守卫以正常权限重启"
                                "（约 5~20 秒，可点右上角 X 放弃）…"), &stWait);
    stLbl.setAlignment(Qt::AlignCenter);
    stLbl.setWordWrap(true);
    QProgressBar stBar(&stWait);
    stBar.setRange(0, 0);   // 忙碌指示
    stLay.addWidget(&stLbl);
    stLay.addWidget(&stBar);
    const QString sDonePath = sAutodev + QStringLiteral("/relaunch_done_")
                              + sId + QStringLiteral(".txt");
    bool bDone = false;
    QElapsedTimer tmTotal;
    tmTotal.start();
    QTimer stTimer(&stWait);
    QObject::connect(&stTimer, &QTimer::timeout, &stWait, [&]() {
        if (QFile::exists(sDonePath)) {
            bDone = true;
            stWait.accept();
        } else if (tmTotal.elapsed() > 90000) {
            stWait.reject();
        } else if (tmSinceTrig.elapsed() > 10000) {
            fnTrigger();          // 拍点碰撞重试
            tmSinceTrig.restart();
        }
    });
    stTimer.start(500);
    stWait.exec();
    if (!bDone) {
        fnRollback();
    }
    return bDone;
}

int main(int argc, char* argv[]) {
    // 2026.10.11 进程外 dump 助手模式：最先分流（早于 QApplication/过滤器安装——
    //   助手自身不装崩溃过滤器，意外崩溃直接系统默认处理，防助手拉助手递归）。
    //   由 UnhandledExFilter 在崩溃时拉起，为指定 pid 写可用 dump（见 CCrashDump.cpp）。
    if (argc >= 6 && std::strcmp(argv[1], "--crash-dump-helper") == 0) {
        return CCrashDump::RunDumpHelper(argc, argv);
    }
    // 2026.08.22 崩溃转储：崩溃/abort/purecall/std::terminate 等异常退出时
    //   在 <exe 目录>\dump\ 落 MiniDump（最先装，覆盖后续所有路径，含 --mcp-ask-server 模式）。
    CCrashDump::Install();
    // 2026.10.28 qFatal 见证（静默退出排查与加固方案改动一）：必须在任何 QApplication
    //   构造前安装，覆盖 --mcp-ask-server/--ask/--sandbox/--diag-settings 全部模式分支
    CFatalWitness::Install();
    // MCP ask-user server 模式：claude 经 --mcp-config 以子进程拉起本 exe，
    // 跑 stdio JSON-RPC（暴露 ask_user 工具），不启动 GUI。
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--mcp-ask-server") == 0) {
            QCoreApplication app(argc, argv);
            CMcpAskServer server;
            server.Start();
            return app.exec();
        }
        // 2026-09-12 --ask 弹窗确认模式（手工审批，DSH/Pi/Codex/Hermes 全后端通用）：
        //   助手经 Bash 运行 "%AUTOCODE_ASK_EXE%" --ask <超时秒> "问题"（环境由各
        //   runner InjectAskEnv 注入），本进程经 AUTOCODE_ASK_PIPE 连到所属主实例的
        //   AskServer（同 claude ask_user MCP 的转发协议），弹窗由主实例弹（CAskUserDialog），
        //   答复回写本进程 stdout（UTF-8）。退出码：0=已答复 / 2=取消或关窗 /
        //   3=超时 / 4=服务不可用。用法：AutoCode.exe --ask 600 "要确认的问题"。
        if (std::strcmp(argv[i], "--ask") == 0) {
            return RunAskMode(argc, argv);
        }
        // 2026-09-26 --sandbox 沙箱命令模式（内置测试沙箱，全后端通用）：
        //   "<AutoCode.exe>" --sandbox windows / capture <hwnd> / click <hwnd> <x> <y> /
        //   type <hwnd> <文本> / tree <hwnd> / restore <hwnd> / restore-all ...
        //   （环境 AUTOCODE_ASK_PIPE 由 runner InjectAskEnv 注入，同 --ask 通道）。
        if (std::strcmp(argv[i], "--sandbox") == 0) {
            return RunSandboxMode(argc, argv);
        }
        // 2026.09.09 v2.2.146 隐藏诊断模式（见 RunSettingsDiag 注释）。须在 QApplication
        //   构造前分派：RunSettingsDiag 自建 QApplication，Qt 进程内仅允许一个实例，
        //   后分派会二次构造（断言构建直接 abort / Release 覆盖 self）。
        if (std::strcmp(argv[i], "--diag-settings") == 0) {
            return RunSettingsDiag(argc, argv);
        }
    }

    QApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("AutoCode"));
    app.setOrganizationName(QStringLiteral("AutoCode"));

    // 2026-11-27 Windows 最近使用集成前置：显式 AppUserModelID（按 exe 路径哈希派生，
    //   不同部署副本独立、同 exe 多实例同组，维持既有任务栏分组形态），供任务栏
    //   跳转列表「最近打开的工程」（CShellRecent）挂靠。须在任何窗口创建前设置。
    CShellRecent::SetProcessAppUserModelID();

    // 2026.10.28 临时文件统一根清扫：exe同级~Temperary 内超 30 天的残留文件/
    //   目录（崩溃/跳过收尾的泄漏）及系统临时目录历史遗留 autocode_* 一并
    //   清除（用户指令）；启动时一次即可，目录小扫得快不碍启动。
    const int iSwept = CTempPaths::SweepExpired(30);
    if (iSwept > 0) {
        qDebug() << "[CTempPaths] swept" << iSwept << "expired temp entries";
    }

    // 2026.10.16 菜单图标尺寸升级：QMenu 图标列 16→20px（与 11pt 菜单字体行高匹配，
    //   代理样式只覆盖「菜单上下文」的 PM_SmallIconSize，其余 metric 全透传基础样式）。
    app.setStyle(new CAppStyle(QStringLiteral("windowsvista")));

    // FR-10：应用图标（任务栏 / 标题栏 / 自绘标题栏 / exe 资源 四入口）。
    app.setWindowIcon(QIcon(QStringLiteral(":/icons/app.ico")));

    // 2026-11-26 pi 会话正本每日自动备份（助手档案的终极正本在 ~/.pi/agent/sessions，
    //   磁盘故障/误删无任何兑底；启动时每日一次增量镜像到 exe 目录 pi_sessions_backup，
    //   detached 不阻塞启动，双 exe 部署面天然双备份）。
    {
        const QString sDst = QCoreApplication::applicationDirPath()
                             + QStringLiteral("/pi_sessions_backup");
        const QString sStamp = sDst + QStringLiteral("/stamp-")
            + QDate::currentDate().toString(QStringLiteral("yyyyMMdd"))
            + QStringLiteral(".ok");
        if (!QFile::exists(sStamp)) {
            QDir().mkpath(sDst);
            QFile fStamp(sStamp);
            if (fStamp.open(QIODevice::WriteOnly)) {
                fStamp.write("ok");
                fStamp.close();
            }
            QProcess::startDetached(QStringLiteral("robocopy"),
                {QDir::homePath() + QStringLiteral("/.pi/agent/sessions"), sDst,
                 QStringLiteral("/E"), QStringLiteral("/XO"), QStringLiteral("/R:1"),
                 QStringLiteral("/W:1"), QStringLiteral("/NFL"), QStringLiteral("/NDL"),
                 QStringLiteral("/NP"), QStringLiteral("/NJH"), QStringLiteral("/NJS")});
        }
    }

    // 全局字体设为 11 号（保留系统默认字体族）
    QFont fntApp = app.font();
    fntApp.setPointSize(11);
    app.setFont(fntApp);

    // 全局 QMenu 浅色样式：Windows「深色应用模式」下 QTextBrowser/QPlainTextEdit 的
    // 默认右键菜单（复制/全选）会继承深色调，文字与背景都偏暗、不可读。此处统一把
    // 所有弹出/右键菜单（含菜单栏下拉）强制浅色，保证可读。QMenuBar 本体仍保持原生。
    app.setStyleSheet(QStringLiteral(
        "QMenu { background-color: #ffffff; color: #1f2937;"
        "        border: 1px solid #d1d5db; padding: 4px 0; }"
        "QMenu::item { background-color: transparent; padding: 5px 26px 5px 22px;"
        "              border-radius: 3px; }"
        // 2026.09.17 菜单图标列右移 8px（offscreen 实测：Qt 样式表下图标恒贴左 x≈3，
        //   item 的 padding-left 只推文字不推图标，唯 QMenu::icon{left:N} 精确可控）。
        "QMenu::icon { left: 8px; }"
        "QMenu::item:selected { background-color: #dbeafe; color: #1e40af; }"
        "QMenu::item:disabled { color: #9ca3af; }"
        "QMenu::separator { height: 1px; background: #e5e7eb; margin: 4px 8px; }"
        // QMenuBar 本体统一浅色（系统深色模式下原生菜单栏会深底灰字不可读，与 QMenu 一致强制浅底深字）。
        "QMenuBar { background-color: #ffffff; color: #1f2937; }"
        "QMenuBar::item { background-color: transparent; padding: 5px 10px; border-radius: 3px; }"
        "QMenuBar::item:selected { background-color: #dbeafe; color: #1e40af; }"));

    // 2026-10-31 部署标签竞态自检；2026-11-19 v2 守卫桥自愈：副本目录刻意 Low
    //   （沙箱可写面，OI 继承）——新落 exe 生即 Low，守卫 5 分钟拍点前启动的
    //   实例整进程 Low，受 No-Write-Up 限制无法写任何 Medium 工程（选工程对话
    //   框里新建文件夹都被拒）。实测证明 Low 进程重启自身永远仍 Low（子 IL=
    //   min(父IL,exe标签)，旧版 QProcess 自愈无效），现改为：自修标签 → 触发
    //   守卫计划任务（Medium）拉起新实例 → 交接退出；守卫不可用则告警（标签
    //   已自修，直接重启即可，无需等待拍点）。本块置于启动页之前。
    {
        HANDLE hTok = nullptr;
        bool bLowIl = false;
        if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hTok)) {
            DWORD dwNeed = 0;
            GetTokenInformation(hTok, TokenIntegrityLevel, nullptr, 0, &dwNeed);
            if (dwNeed > 0) {
                std::vector<char> aBuf(dwNeed);
                if (GetTokenInformation(hTok, TokenIntegrityLevel, aBuf.data(),
                                        dwNeed, &dwNeed)) {
                    const auto* pLabel =
                        reinterpret_cast<TOKEN_MANDATORY_LABEL*>(aBuf.data());
                    const DWORD dwSub = *GetSidSubAuthorityCount(pLabel->Label.Sid);
                    bLowIl = *GetSidSubAuthority(pLabel->Label.Sid, int(dwSub) - 1)
                             < SECURITY_MANDATORY_MEDIUM_RID;
                }
            }
            CloseHandle(hTok);
        }
        // 交接落笔：--il-relaunch=<id> 实例（通常 Medium）启动即写 done，等待中
        //   的旧实例见即退出；取最后一个 --il-relaunch（守卫多次接力以最新为准）。
        QString sHandoffId;
        for (const QString& sArg : app.arguments()) {
            if (sArg.startsWith(QStringLiteral("--il-relaunch"))) {
                const int iEq = sArg.indexOf(QLatin1Char('='));
                sHandoffId = iEq >= 0 ? sArg.mid(iEq + 1) : QStringLiteral("0");
            }
        }
        if (!sHandoffId.isEmpty()) {
            IlWriteHandoffDone(sHandoffId);
        }
        if (bLowIl) {
            qDebug() << "[IL] Low integrity on start -> fix label + guard relaunch";
            IlFixExeLabelToMedium(QCoreApplication::applicationFilePath());
            QStringList aOrig = app.arguments();
            if (!aOrig.isEmpty()) {
                aOrig.removeFirst();   // argv[0]=自身路径，请求行里单独携带
            }
            if (IlGuardRelaunchAndWait(aOrig)) {
                return 0;   // 新 Medium 实例已接手，本进程退场
            }
            QMessageBox stWarn;
            stWarn.setIcon(QMessageBox::Warning);
            QFont fWarn = stWarn.font();
            fWarn.setPointSize(11);   // 全局 UI 11 号
            stWarn.setFont(fWarn);
            stWarn.setWindowTitle(QStringLiteral("程序完整性异常"));
            stWarn.setText(QStringLiteral(
                "AutoCode 本次以 Low 完整性启动（部署标签竞态），已自动修复 "
                "exe 标签，但标签守卫未响应，无法自动重启。\n本次会话无法写入"
                "任何工程文件（新建文件夹/创建文件会被拒绝）。\n\n请关闭 "
                "AutoCode 后立即重新启动（无需等待）。"));
            stWarn.exec();   // 告警后继续运行（只读操作可用）
        }
    }

    // 2026.10.09 启动界面：主窗口构造/显示前先弹「最近打开」启动页（launcher 模式）——
    //   双击/「打开」= 启动后直接进入选中工程；「跳过」= 改开 exe 同级 AutoCode 工作
    //   目录（2026.10.14 起不再进空主界面：免选工程即可建任务/对话助手，不算工程、
    //   不进最近列表）；「退出」= 直接结束进程（不构造主窗口、不进主循环）。右键删除
    //   的条目经临时 CProjectManager 落 MRU，主窗口构造时 LoadRecent 读到的即删除后
    //   的表。
    //   --no-launcher：跳过启动页（自动化/沙箱脚本直达主界面用）。
    bool bNoLauncher = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--no-launcher") == 0) {
            bNoLauncher = true;
            break;
        }
    }
    QString sStartupProject;
    // 2026.10.14 启动页「跳过」→ 打开 exe 同级 AutoCode 工作目录（不存在则创建）：
    //   免选工程即可建任务/对话助手；不算工程，主窗口侧旁路最近列表记录。
    bool bStartupWorkspace = false;
    // 2026-11-27 任务栏跳转列表直达参数：--project <工程目录>——跳转列表条目即
    //   <本exe> --project "<工程目录>"，点击启动新实例直达该工程，绕过启动页。
    //   目录不存在则按无参启动处理（走启动页），残项会在下次 MRU 重建时被剔除。
    {
        const QStringList aArgs = app.arguments();
        for (int i = 1; i + 1 < aArgs.size(); ++i) {
            if (aArgs.at(i) == QStringLiteral("--project")
                && QDir(aArgs.at(i + 1)).exists()) {
                sStartupProject = QDir(aArgs.at(i + 1)).absolutePath();
                bNoLauncher = true;
                break;
            }
        }
    }
    if (!bNoLauncher) {
        CProjectManager stPmLaunch;          // 轻量实例（构造为空，仅 LoadRecent 读 MRU）
        stPmLaunch.LoadRecent();
        // 2026-11-27 启动即对账：用 MRU 重建任务栏跳转列表（剔除已删除工程的
        //   残项）——与启动页右键删除共用同一收口。
        CShellRecent::UpdateProjectJumpList(stPmLaunch.RecentProjects());
        CRecentProjectsDialog stLaunch(stPmLaunch.RecentProjects(),
                                       stPmLaunch.RecentOpenCounts(),
                                       stPmLaunch.ConfigFilePath(),
                                       CRecentProjectsDialog::EMode::kLauncher);
        const int iRc = stLaunch.exec();
        for (const QString& sPath : stLaunch.RemovedPaths()) {
            stPmLaunch.RemoveRecent(sPath);
        }
        // 2026-11-27 启动页删除的工程同步剔出任务栏跳转列表（MRU 已收口，重建即可）
        if (!stLaunch.RemovedPaths().isEmpty()) {
            CShellRecent::UpdateProjectJumpList(stPmLaunch.RecentProjects());
        }
        if (stLaunch.ExitRequested()) {
            return 0;
        }
        if (stLaunch.SkipRequested()) {
            const QString sWs = QCoreApplication::applicationDirPath()
                                + QStringLiteral("/AutoCode");
            if (QDir().mkpath(sWs)) {   // 已存在时幂等成功；失败则退回空主界面
                sStartupProject = sWs;
                bStartupWorkspace = true;
            }
        } else if (iRc == QDialog::Accepted) {
            sStartupProject = stLaunch.SelectedPath();
        }
    }

    // 2026-10-14 任务编排设计：加载 <exe>/prompts/orchestration.json（缺文件自动种子
    //   默认编排）并注册自定义阶段（EStage≥100）进运行期定义表——后续任何
    //   FindStage/新建任务对话框/执行引擎均即刻可见；设计窗口保存后再增量重注册。
    COrchConfig::Instance()->ApplyToRuntime();

    CMainWindow window;
    window.show();
    // 启动页选定的工程在主窗口 show 后打开（多实例锁确认框等弹窗需要主窗口作宿主）。
    if (!sStartupProject.isEmpty()) {
        window.OpenStartupProject(sStartupProject, bStartupWorkspace);
    }
    return app.exec();
}
