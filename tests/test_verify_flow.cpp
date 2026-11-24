#include <QtTest/QtTest>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTextStream>

#include "core/StageDef.h"
#include "core/CStageMachine.h"
#include "core/TaskTypes.h"
#include "project/CGuideFingerprintScanner.h"
#include "project/CProjectManager.h"
#include "orch/CTaskOrchestrator.h"
#include "core/CTaskInfo.h"   // 2026-10-09 autoNameRetryAfterCrash 建任务对象
#include <QProcess>
#include "agent/CHermesRunner.h"
#include "agent/CAgentRunnerBase.h"
#include "agent/CAgentRunnerFactory.h"
#include <QTemporaryDir>
#include <QStandardPaths>
#include <QTest>
#include <QDir>
#ifdef Q_OS_WIN
#include <windows.h>   // 2026-10-17 DSH 额外可写目录双条件回归（DACL/SACL 验证）
#include <accctrl.h>
#include <aclapi.h>
#include <sddl.h>
#endif

// 本轮（be3fd900）新增/修改的纯逻辑单元测试。
// 覆盖范围：
//   AC2.1/AC2.4 —— Verify 阶段元数据完整、工具集不低于 Develop。
//   AC2.2/AC-N1 —— Verify 编入 Feature / Bugfix 两流程（CodeReview 后、Test 前）；既有 1~13 编号与流转不变。
//   AC1.2      —— 指纹 Diff 命中 新增 / 修改 / 删除 三类。
//   AC1.4      —— 无变化时 WriteIncremental 不改指纹表（逐字节保留未变行）。
//   AC1.5      —— ScanProject 排除隐藏目录（.git/.vs 等）+ .autodev（2026.08.26 新缺省）。
// 不覆盖：UI（FR3/FR4，依赖 GUI）、验证阶段实际执行（FR2.3，需跑 Claude + 真实工程编译）。
class CTestVerifyFlow : public QObject {
    Q_OBJECT

private:
    // 构造一个临时工程根（含 .autodev），返回其绝对路径。调用方负责清理。
    QString MakeSandbox() {
        const QString sRoot = QDir::tempPath() + QStringLiteral("/ac_verify_test_") +
            QString::number(reinterpret_cast<quintptr>(this));
        QDir().mkpath(sRoot);
        QDir().mkpath(sRoot + QStringLiteral("/.autodev"));
        return sRoot;
    }

    static void Wipe(const QString& a_sDir) {
        QDir(a_sDir).removeRecursively();
    }

    // 在工程根写一个文件（自动建父目录），返回正斜杠相对路径。
    static QString WriteFile(const QString& a_sRoot, const QString& a_sRel,
                             const QByteArray& a_sData) {
        const QString sAbs = a_sRoot + QLatin1Char('/') + a_sRel;
        QFileInfo(sAbs).dir().mkpath(QStringLiteral("."));
        QFile f(sAbs);
        f.open(QIODevice::WriteOnly | QIODevice::Truncate);
        f.write(a_sData);
        f.close();
        return a_sRel;
    }

    // 构造一段最小但合法的 guide.md（含指纹表 BEGIN..END 段），写入 <root>/.autodev/guide.md。
    // a_aFp 为指纹表行（已格式化或原文）。返回 guide 全文。
    static QString WriteGuideWithFp(const QString& a_sRoot,
                                    const QList<SFileFingerprint>& a_aFp) {
        const QString sGuidePath = a_sRoot + QStringLiteral("/.autodev/guide.md");
        QString sBody;
        sBody += QStringLiteral("# 工程指引\n\n一些描述文字。\n\n");
        sBody += CGuideFingerprintScanner::s_sBeginMarker + QStringLiteral("\n");
        sBody += QStringLiteral("```autocode-fp\n");
        sBody += QStringLiteral("# 相对路径 | 字节数 | 修改时间(UTC ms) | hash(可选)\n");
        for (const SFileFingerprint& rFp : a_aFp) {
            sBody += FmtFpLine(rFp) + QStringLiteral("\n");
        }
        sBody += QStringLiteral("```\n");
        sBody += CGuideFingerprintScanner::s_sEndMarker + QStringLiteral("\n");
        QFile f(sGuidePath);
        f.open(QIODevice::WriteOnly | QIODevice::Truncate);
        f.write(sBody.toUtf8());
        f.close();
        return sBody;
    }

    // 直接构造一个指纹（避免依赖文件系统 mtime 精度）。
    static SFileFingerprint MkFp(const QString& a_sPath, qint64 a_iSize, qint64 a_iMsUtc) {
        SFileFingerprint stFp;
        stFp.sRelPath = a_sPath;
        stFp.iSize    = a_iSize;
        stFp.dtMtime  = QDateTime::fromMSecsSinceEpoch(a_iMsUtc);
        return stFp;
    }

    // 与扫描器 FormatFpLine 同格式（私有不可访问，测试内自行复刻）：路径 | 字节数 | UTC ms | hash(-)
    static QString FmtFpLine(const SFileFingerprint& a_stFp) {
        const qint64 iMs = a_stFp.dtMtime.isValid()
            ? a_stFp.dtMtime.toUTC().toMSecsSinceEpoch() : 0;
        const QString sHash = a_stFp.sHash.isEmpty()
            ? QStringLiteral("-") : a_stFp.sHash;
        return QStringLiteral("%1 | %2 | %3 | %4")
            .arg(a_stFp.sRelPath).arg(a_stFp.iSize).arg(iMs).arg(sHash);
    }

private slots:
    // ============ 2026-10-17 DSH 额外可写目录放行双条件回归（ACE+Low 标签） ============
    //   实害：TukanPrint 工程沙箱内链接落宿主 PlugIns 报 LNK1104/Access denied；
    //   harness 受限令牌被 restrictTokenIntegrity 降到 Low IL，只授 DACL workspace
    //   SID ACE 不够——Low 令牌写 Medium 目录被 No-Write-Up 拒，必须同 SACL 补
    //   Low 标签（harness grantWrite 同款双写）。
    //   2026-10-21 权限模式拆分：缺省 danger-full-access（沙箱关）只授 ACE 不打
    //   标签（目录保持中性，遗留 Low 标签的清理走 RestoreNeutralSecurity）；
    //   workspace-write 沙箱模式下双条件契约不回退。
    void testDshExtraWriteDirsAclAndLabel() {
        QTemporaryDir oTmp;
        QVERIFY(oTmp.isValid());
        const QString sWork  = oTmp.path() + QStringLiteral("/ws");
        const QString sExtra = oTmp.path() + QStringLiteral("/extra");
        QVERIFY(QDir().mkpath(sWork));
        QVERIFY(QDir().mkpath(sExtra));
        // 标签/ACE 扫描（两模式复用）：DACL 找 mask=GRANT_MASK、OI|CI、S-1-4-* 的
        //   allow ACE；SACL 找 Low（S-1-16-4096）标签 ACE。
        const QString sNative = QDir::toNativeSeparators(sExtra);
        auto fnpScan = [&](BOOL& abAcl, BOOL& abLabel) {
            abAcl = FALSE;
            abLabel = FALSE;
            PACL pDacl = nullptr, pSacl = nullptr;
            PSECURITY_DESCRIPTOR pSd = nullptr;
            if (GetNamedSecurityInfoW(
                    reinterpret_cast<const wchar_t*>(sNative.utf16()), SE_FILE_OBJECT,
                    DACL_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION,
                    nullptr, nullptr, &pDacl, &pSacl, &pSd) != ERROR_SUCCESS) {
                return;
            }
            struct CSdGuard {
                PSECURITY_DESCRIPTOR p;
                ~CSdGuard() { if (p != nullptr) { LocalFree(p); } }
            } stGuard{ pSd };
            const DWORD kGrant = (FILE_GENERIC_WRITE | DELETE | FILE_DELETE_CHILD)
                                 & ~STANDARD_RIGHTS_WRITE;
            if (pDacl != nullptr) {
                for (DWORD i = 0; i < pDacl->AceCount; ++i) {
                    void* pAce = nullptr;
                    if (!GetAce(pDacl, i, &pAce) || pAce == nullptr) { continue; }
                    const auto* pHdr = static_cast<const ACE_HEADER*>(pAce);
                    if (pHdr->AceType != ACCESS_ALLOWED_ACE_TYPE) { continue; }
                    const auto* pAllow = static_cast<const ACCESS_ALLOWED_ACE*>(pAce);
                    if (pAllow->Mask != kGrant) { continue; }
                    if ((pHdr->AceFlags & (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE))
                            != (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE)) {
                        continue;
                    }
                    LPWSTR wsSid = nullptr;
                    if (ConvertSidToStringSidW(
                            reinterpret_cast<PSID>(const_cast<unsigned long*>(&pAllow->SidStart)),
                            &wsSid) && wsSid != nullptr) {
                        const QString sSid = QString::fromWCharArray(wsSid);
                        LocalFree(wsSid);
                        if (sSid.startsWith(QStringLiteral("S-1-4-"))) { abAcl = TRUE; }
                    }
                }
            }
            if (pSacl != nullptr) {
                for (DWORD i = 0; i < pSacl->AceCount; ++i) {
                    void* pAce = nullptr;
                    if (!GetAce(pSacl, i, &pAce) || pAce == nullptr) { continue; }
                    const auto* pHdr = static_cast<const ACE_HEADER*>(pAce);
                    if (pHdr->AceType != SYSTEM_MANDATORY_LABEL_ACE_TYPE) { continue; }
                    const auto* pLbl = static_cast<const SYSTEM_MANDATORY_LABEL_ACE*>(pAce);
                    LPWSTR wsSid = nullptr;
                    if (ConvertSidToStringSidW(
                            reinterpret_cast<PSID>(const_cast<unsigned long*>(&pLbl->SidStart)),
                            &wsSid) && wsSid != nullptr) {
                        const QString sSid = QString::fromWCharArray(wsSid);
                        LocalFree(wsSid);
                        if (sSid == QStringLiteral("S-1-16-4096")) { abLabel = TRUE; }
                    }
                }
            }
        };

        // ① 缺省（danger-full-access）：授 workspace SID ACE、不打 Low 标签，
        //   幂等二跑。
        QCOMPARE(CDeepSeekRunner::ApplyExtraWriteDirs(sWork, {sExtra}), 0);
        QCOMPARE(CDeepSeekRunner::ApplyExtraWriteDirs(sWork, {sExtra}), 0);
        BOOL bAcl = FALSE, bLabel = FALSE;
        fnpScan(bAcl, bLabel);
        QVERIFY2(bAcl, "额外目录缺 workspace SID allow ACE");
        QVERIFY2(!bLabel, "danger-full-access 下不应打 Low 标签（沙箱已关保持中性）");

        // ② workspace-write（沙箱在装）：双条件齐备（原契约不回退）；会话静态态
        //   用完即还（防串染其他用例）。
        {
            struct CModeRestore {
                ~CModeRestore() { CDeepSeekRunner::SetDshPermissionMode(QString()); }
            } stModeRestore;
            CDeepSeekRunner::SetDshPermissionMode(QStringLiteral("workspace-write"));
            QCOMPARE(CDeepSeekRunner::ApplyExtraWriteDirs(sWork, {sExtra}), 0);
            fnpScan(bAcl, bLabel);
            QVERIFY2(bAcl, "额外目录缺 workspace SID allow ACE");
            QVERIFY2(bLabel, "额外目录缺 Low 标签（Low IL 令牌 No-Write-Up 会拒）");
        }
    }

    // ============ 2026.10.14 阶段决策解析假驳回死循环回归（ParseDecisionText） ============
    //   现场复现：Test 阶段报告转述历史驳回结论（「不构成本轮驳回」），且决策行内嵌在
    //   总结行中（「测试阶段完成，**决策：通过**。」非行首）→ Tier1 行锚定不命中，
    //   Tier2 尾部扫到「驳回」叙述词 → 通过被误判驳回；因评审通过会重置迭代计数，
    //   循环不触发熔断 → 无限回炉。
    void testParseDecisionText() {
        using E = CTaskOrchestrator;
        // ① 行首决策行：各自命中（基线口径不回退）。
        QCOMPARE(E::ParseDecisionText(QStringLiteral("## 测试结果\n全部通过\n\n决策：通过")),
                 EReviewDecision::Pass);
        QCOMPARE(E::ParseDecisionText(QStringLiteral("发现崩溃\n\n决策：驳回")),
                 EReviewDecision::Reject);
        // ② 现场文本（决策内嵌加粗 + 尾部否定式驳回叙述，无行首决策行）→ 必判通过。
        QCOMPARE(E::ParseDecisionText(QStringLiteral(
            "测试阶段完成，**决策：通过**。**执行摘要**：自编译零错误；"
            "上轮唯一驳回项（向导开-关-开 0xC0000005）一手复证全存活；"
            "退出期崩溃归因（对照实验，非缺陷）：率无差异且与迭代 5 三基线归因完全一致，"
            "判非本插件问题，不构成本轮驳回。失败测试：无。")),
            EReviewDecision::Pass);
        // ③ 无决策行 + 尾部真实驳回语义 → 仍判驳回（保守兜底不放宽）。
        QCOMPARE(E::ParseDecisionText(QStringLiteral(
            "运行了全部测试。3 个用例失败且均为代码缺陷，结论：驳回，退回开发修复。")),
            EReviewDecision::Reject);
        // ④ 全空/无任何信号 → 默认通过。
        QCOMPARE(E::ParseDecisionText(QStringLiteral("完成。")), EReviewDecision::Pass);
    }

    // ============ 2026.09.23 v3.0.219 工作量评估（EstimateAdhocTurns 纯启发式） ============
    //   只升不降、封顶 200；四信号（编号子任务/点名文件/重活关键词/长度）叠加单调。
    void testEstimateAdhocTurns() {
        // ① 小任务：短聊天文本 → 恒等于基值（不下调）。
        QCOMPARE(CTaskOrchestrator::EstimateAdhocTurns(
            QStringLiteral("这个函数是干什么的？"), 40), 40);
        // ② 基值已高：小任务不缩水（用户底线优先）。
        QCOMPARE(CTaskOrchestrator::EstimateAdhocTurns(
            QStringLiteral("看下这个报错"), 150), 150);
        // ③ 多编号子任务：每多一个 +12（3 条 → 40+24=64）。
        QCOMPARE(CTaskOrchestrator::EstimateAdhocTurns(
            QStringLiteral("1.修改标题\n2.调整布局\n3.补充日志"), 40), 64);
        // ④ 点名源文件：每个 +10、去重（两个不同文件 → 40+8(重构)+20=68；重复同名只计一次）。
        QCOMPARE(CTaskOrchestrator::EstimateAdhocTurns(
            QStringLiteral("重构 LayoutModel.cpp 和 DesignerWindow.cpp"), 40), 68);
        QCOMPARE(CTaskOrchestrator::EstimateAdhocTurns(
            QStringLiteral("改 main.cpp，再测 main.cpp"), 40), 50);
        // ⑤ 重活关键词：重构+自测+构建+编译 = 4 个 → 40+8*4=72（封顶 4）。
        QCOMPARE(CTaskOrchestrator::EstimateAdhocTurns(
            QStringLiteral("重构这套代码，自测通过并验证构建编译都绿"), 40), 72);
        // ⑥ 长文本：约 1200 字说明 → 40 + 6*((1196-200)/400 整除=2) = 52。
        {
            const QString sLong = QStringLiteral("详细说明：")
                + QString(QStringLiteral("字")).repeated(1190);
            QCOMPARE(CTaskOrchestrator::EstimateAdhocTurns(sLong, 40), 52);
        }
        // ⑦ 叠加封顶：重活组合不破 200；基值 200 恒 200。
        {
            const int iEst = CTaskOrchestrator::EstimateAdhocTurns(
                QStringLiteral("1.重构\n2.重写\n3.全部\n4.批量\n5.自测\n6.构建")
                + QStringLiteral(" a.cpp b.h c.py d.js e.qml"), 40);
            QVERIFY(iEst <= 200);
        }
        QCOMPARE(CTaskOrchestrator::EstimateAdhocTurns(
            QStringLiteral("1.重构\n2.重写"), 200), 200);
        // ⑧ 空文本 → 基值。
        QCOMPARE(CTaskOrchestrator::EstimateAdhocTurns(QString(), 40), 40);
    }

    // ============ 2026.09.26 专家助手深度模式纯函数（验证轮结论/验收标准提取） ============
    //   ParseDeepVerdict：1=PASS / 0=FAIL（出同行原因）/ -1=无判定行；FAIL 优先。
    //   ExtractDeepCriteria：「## 验收标准」段提取，缺失回退整份计划，恒截 2000。
    // ============ 2026-10-29 专家链提示词收尾清理（用户需求：专家轮清理临时文件）+ 链耗时锚 ============
    //   stub 端到端：深度链规划→执行→验证三分支 stub CLI；断言执行轮 prompt 带
    //   【收尾要求】（清理临时文件）、验证轮 prompt 带"收尾清理"、链起点信号
    //   sigAdhocChainStart 每次新提示词恰发一次（链内轮不发——执行/验证轮不再发）。
    void deepChainCleanupPromptsAndChainAnchor() {
#ifdef Q_OS_WIN
        const QString sNode = QStandardPaths::findExecutable(QStringLiteral("node"));
        if (sNode.isEmpty()) {
            QSKIP("本机无 node，跳过 stub CLI 深度链用例");
        }
        QTemporaryDir oTmp;
        QVERIFY(oTmp.isValid());
        const QString sProj = oTmp.path() + QStringLiteral("/proj");
        QDir().mkpath(sProj + QStringLiteral("/.autodev"));
        const QString sRoot = oTmp.path() + QStringLiteral("/HermesHarness");
        QVERIFY(QDir().mkpath(sRoot + QStringLiteral("/dist")));
        const QString sLog = oTmp.path() + QStringLiteral("/stub_calls.log");
        {
            QFile fCli(sRoot + QStringLiteral("/dist/cli.js"));
            QVERIFY(fCli.open(QIODevice::WriteOnly | QIODevice::Text));
            // 按 prompt 关键字三分支：规划轮→吐计划；执行轮→吐工具事件+文本；
            // 验证轮→吐 VERIFY:PASS。各延时 300ms 保轮次窗口。
            fCli.write(QStringLiteral(
                "let s='';process.stdin.on('data',d=>s+=d);"
                "process.stdin.on('end',()=>{"
                "require('fs').appendFileSync(%1,'===\\n'+s+'\\n');"
                "setTimeout(()=>{"
                "if(s.includes('规划轮')){"
                "console.log(JSON.stringify({type:'assistant',text:'规划中：先读工程相关文件…',model:'stub-model',usage:{input:10,output:5}}));"
                "console.log(JSON.stringify({type:'result',subtype:'success',sessionId:'stub-sid-1',text:'## 目标\\n实现X\\n## 需求清单\\n1. 实现登录功能\\n## 实施步骤\\n1. 改 a.cpp\\n## 验收标准\\n1. 工程可编译'}));"
                "}else if(s.includes('验证轮')){"
                "console.log(JSON.stringify({type:'assistant',text:'（过程稿）逐项核对中：已编译、已读 a.cpp。\\nVERIFY:PASS',model:'stub-model',usage:{input:10,output:5}}));"
                "console.log(JSON.stringify({type:'result',subtype:'success',sessionId:'stub-sid-1',text:'【需求对照】\\n1. 实现登录功能 → ✅已完成：a.cpp 新增播放防抖拦截\\n【改动摘要】a.cpp 新增拦截；无遗留。\\n【验证结论】已编译并逐项核对验收标准。\\nVERIFY:PASS'}));"
                "}else{"
                "console.log(JSON.stringify({type:'tool',tool:'Edit',input:{file_path:'a.cpp'}}));"
                "console.log(JSON.stringify({type:'assistant',text:'已按计划完成实现：a.cpp 新增播放防抖拦截',model:'stub-model',usage:{input:20,output:8}}));"
                "console.log(JSON.stringify({type:'result',subtype:'success',sessionId:'stub-sid-1',text:'实施报告：1) a.cpp 新增播放防抖拦截；2) 新增单元测试 MediaHelpTest；无遗留问题。'}));"
                "}"
                "},300);"
                "});")
                .arg(QStringLiteral("'") + sLog + QStringLiteral("'"))
                .toUtf8());
            fCli.close();
        }
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendHermes);
        CHermesRunner::SetHermesRoot(sRoot);
        CHermesRunner::SetHermesNodePath(sNode);
        CHermesRunner::SetHermesModel(QStringLiteral("stub-model"));
        CHermesRunner::SetHermesApiKey(QStringLiteral("sk-stub"));
        CHermesRunner::SetHermesBaseUrl(QStringLiteral("http://stub:9000"));
        CHermesRunner::SetHermesHomeOverride(oTmp.path() + QStringLiteral("/home"));

        CProjectManager stPm(nullptr);
        QVERIFY(stPm.Open(sProj));
        CTaskOrchestrator stOrch(&stPm);
        CTaskOrchestrator::SetAdhocDeepOverride(1);   // 强制深度链
        int iFinished = 0;
        int iChainStart = 0;
        QStringList aEvents;
        QStringList aTexts;   // 2026-10-30 静默输出观测：而板上屏的 assistant 文本
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocFinished,
                         [&](const QString&) { ++iFinished; });
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocChainStart,
                         [&](const QString&) { ++iChainStart; });
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocEvent,
                         [&](const QString&, const QString& sKind, const QString&) {
                             aEvents << sKind; });
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocAssistantText,
                         [&](const QString&, const QString& sText) { aTexts << sText; });

        stOrch.SubmitAdhoc(QStringLiteral("asst-deep"), QStringLiteral("实现登录功能"),
                           CTaskOrchestrator::PermAuto, QString(), nullptr);
        // 收敛：深度链 PASS → sigAdhocFinished（DeferredDrain 1.5s 无队列 no-op）。
        for (int iWait = 0; iWait < 800 && iFinished < 1; ++iWait) {
            QTest::qWait(100);
        }
        QCOMPARE(iFinished, 1);
        QVERIFY(aEvents.contains(QStringLiteral("deep_verify_pass")));
        QVERIFY(aEvents.contains(QStringLiteral("done")));

        // 链起点恰 1 次（SubmitAdhoc 发；规划/执行/验证轮不发）。
        QCOMPARE(iChainStart, 1);

        // stub 三次调用：#2 执行轮 prompt 含计划+收尾清理要求；#3 验证轮含收尾清理。
        QFile fLog(sLog);
        QVERIFY(fLog.open(QIODevice::ReadOnly));
        const QString sCalls = QString::fromUtf8(fLog.readAll());
        fLog.close();
        QCOMPARE(sCalls.count(QStringLiteral("===")), 3);
        const int iM1 = static_cast<int>(sCalls.indexOf(QStringLiteral("===")));
        const int iM2 = static_cast<int>(sCalls.indexOf(QStringLiteral("==="), iM1 + 3));
        const int iM3 = static_cast<int>(sCalls.lastIndexOf(QStringLiteral("===")));
        const QString sExecCall = sCalls.mid(iM2, iM3 - iM2);
        const QString sVerifyCall = sCalls.mid(iM3);
        QVERIFY2(sExecCall.contains(QStringLiteral("【专家模式·实施计划】")),
                 "执行轮应携带规划产出的实施计划");
        QVERIFY2(sExecCall.contains(QStringLiteral("【收尾要求】"))
                     && sExecCall.contains(QStringLiteral("临时文件")),
                 "执行轮 prompt 应带收尾清理要求（2026-10-29 用户需求）");
        QVERIFY2(sExecCall.contains(QStringLiteral("【实施报告要求】")),
                 "执行轮 prompt 应带实施报告口径（不面向用户叙述，2026-10-30）");
        QVERIFY2(sVerifyCall.contains(QStringLiteral("收尾清理"))
                     && sVerifyCall.contains(QStringLiteral("临时文件")),
                 "验证轮 prompt 应带收尾清理要求");
        QVERIFY2(sVerifyCall.contains(QStringLiteral("VERIFY:PASS")),
                 "验证轮按验收标准判定");
        // 2026-10-30 深链静默输出 + 专家轮统一输出口径：验证轮 prompt 注入执行轮
        //   实施报告并要求综合报告；执行/验证轮流式文本不上屏，链尾由验证轮
        //   终答统一外显。2026-11-02 报告改需求对照式（用户需求：总结太复杂抓不住
        //   重点）：【需求对照】首段逐条对照需求清单（规划产出，含用户请求拆解）+
        //   【改动摘要】+【验证结论】三段，PASS 仅当全部 ✅。
        QVERIFY2(sVerifyCall.contains(QStringLiteral("【执行Agent实施报告】"))
                     && sVerifyCall.contains(QStringLiteral("实施报告：1) a.cpp")),
                 "验证轮 prompt 应注入执行轮 result 终答（实施报告）");
        QVERIFY2(sVerifyCall.contains(QStringLiteral("【需求清单】"))
                     && sVerifyCall.contains(QStringLiteral("1. 实现登录功能")),
                 "验证轮 prompt 应注入规划产出的需求清单（2026-11-02 需求对照；"
                 "编号行仅来自规划段提取，用户原始请求无编号）");
        QVERIFY2(sVerifyCall.contains(QStringLiteral("【需求对照】"))
                     && sVerifyCall.contains(QStringLiteral("【改动摘要】"))
                     && sVerifyCall.contains(QStringLiteral("【验证结论】")),
                 "验证轮 prompt 应要求需求对照式三段报告结构");
        QVERIFY2(sVerifyCall.contains(QStringLiteral("✅已完成"))
                     && sVerifyCall.contains(QStringLiteral("未完成")),
                 "验证轮应定义逐条状态标记（已完成/未完成/部分/未验证）");
        const QString sAllTexts = aTexts.join(QLatin1Char('\n'));
        QVERIFY2(!sAllTexts.contains(QStringLiteral("已按计划完成实现")),
                 "执行轮流式文本应被静默（不上屏）");
        QVERIFY2(!sAllTexts.contains(QStringLiteral("（过程稿）")),
                 "验证轮流式文本应被静默（不上屏）");
        QCOMPARE(sAllTexts.count(QStringLiteral("【需求对照】")), 1);   // 仅 PASS 报告一次

        CTaskOrchestrator::SetAdhocDeepOverride(-1);
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendClaude);
        CHermesRunner::SetHermesRoot(QString());
        CHermesRunner::SetHermesNodePath(QString());
        CHermesRunner::SetHermesHomeOverride(QString());
#else
        QSKIP("非 Windows 平台跳过");
#endif // Q_OS_WIN
    }

    // ============ 2026-11-20 全后端百分比自动压缩（FinishAdhocSuccess 主动触发） ============
    //   非 claude 后端原先只靠「超窗报错自愈」（需干净 exceeds 文案），中继/网关对
    //   超大会话直接掐流时永远不触发（11-20 pi 49 万 token 会话连败实录）。修复后：
    //   轮次成功收尾时 fill ≥ AutoCompactPct × 窗口 → 自动压缩两步（fork 摘要→
    //   重播种）。Hermes 桩验证：大占用首轮触发 compact_start/compact_done 且摘要
    //   prompt 真实下发；压缩后小占用轮不再触发（每会话仅一次）。
    void adhocAutoCompactAllBackends() {
#ifdef Q_OS_WIN
        const QString sNode = QStandardPaths::findExecutable(QStringLiteral("node"));
        if (sNode.isEmpty()) {
            QSKIP("本机无 node，跳过 stub CLI 自动压缩用例");
        }
        QTemporaryDir oTmp;
        QVERIFY(oTmp.isValid());
        const QString sProj = oTmp.path() + QStringLiteral("/proj");
        QDir().mkpath(sProj + QStringLiteral("/.autodev"));
        const QString sRoot = oTmp.path() + QStringLiteral("/HermesHarness");
        QVERIFY(QDir().mkpath(sRoot + QStringLiteral("/dist")));
        const QString sLog = oTmp.path() + QStringLiteral("/stub_calls.log");
        {
            QFile fCli(sRoot + QStringLiteral("/dist/cli.js"));
            QVERIFY(fCli.open(QIODevice::WriteOnly | QIODevice::Text));
            // prompt 含 BIG → assistant usage input 160000（窗口探测 stub-model=200K，
            // 默认 75% 阈值 150K → 触发）；否则 usage 5000（压缩两步轮与控制轮不触发）。
            fCli.write(QStringLiteral(
                "let s='';process.stdin.on('data',d=>s+=d);"
                "process.stdin.on('end',()=>{"
                "require('fs').appendFileSync(%1,'===\\n'+s+'\\n');"
                "setTimeout(()=>{"
                "const big=s.includes('BIG');"
                "console.log(JSON.stringify({type:'assistant',text:big?'大占用轮':'普通轮',model:'stub-model',usage:{input:big?160000:5000,output:5}}));"
                "console.log(JSON.stringify({type:'result',subtype:'success',sessionId:'stub-sid-ac',text:big?'首轮完成':'完成'}));"
                "},300);"
                "});")
                .arg(QStringLiteral("'") + sLog + QStringLiteral("'"))
                .toUtf8());
            fCli.close();
        }
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendHermes);
        CHermesRunner::SetHermesRoot(sRoot);
        CHermesRunner::SetHermesNodePath(sNode);
        CHermesRunner::SetHermesModel(QStringLiteral("stub-model"));
        CHermesRunner::SetHermesApiKey(QStringLiteral("sk-stub"));
        CHermesRunner::SetHermesBaseUrl(QStringLiteral("http://stub:9000"));
        CHermesRunner::SetHermesHomeOverride(oTmp.path() + QStringLiteral("/home"));

        CProjectManager stPm(nullptr);
        QVERIFY(stPm.Open(sProj));
        CTaskOrchestrator stOrch(&stPm);
        int iFinished = 0;
        int iCompactStart = 0;
        int iCompactDone = 0;
        QStringList aTexts;
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocFinished,
                         [&](const QString&) { ++iFinished; });
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocEvent,
                         [&](const QString&, const QString& sKind, const QString&) {
                             if (sKind == QStringLiteral("compact_start")) { ++iCompactStart; }
                             if (sKind == QStringLiteral("compact_done")) { ++iCompactDone; }
                         });
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocAssistantText,
                         [&](const QString&, const QString& sText) { aTexts << sText; });

        // ① 大占用轮：成功收尾即自动压缩两步（收尾 done → compact_start → 摘要 →
        //   重播种 → compact_done）。finished：首轮 + 重播种收尾 = 2。
        stOrch.SubmitAdhoc(QStringLiteral("asst-ac"), QStringLiteral("BIG 查看工程结构"),
                           CTaskOrchestrator::PermAuto, QString(), nullptr);
        for (int iWait = 0; iWait < 800 && iCompactDone < 1; ++iWait) {
            QTest::qWait(100);
        }
        QCOMPARE(iCompactStart, 1);
        QCOMPARE(iCompactDone, 1);
        QVERIFY(iFinished >= 2);
        // 摘要 prompt 真实下发到桩（含精炼总结要求）；重播种 prompt = 摘要正文。
        QFile fLog(sLog);
        QVERIFY(fLog.open(QIODevice::ReadOnly));
        const QString sCalls = QString::fromUtf8(fLog.readAll());
        fLog.close();
        QVERIFY2(sCalls.contains(QStringLiteral("精炼总结")),
                 "压缩两步的摘要请求应真实下发");
        // 桩调用 ≥3（首轮+摘要+重播种；命名探针在长等待窗口内可能加插一轮）。
        QVERIFY(sCalls.count(QStringLiteral("===")) >= 3);
        // ② 压缩后同会话小占用轮：不再触发（fill 5000 < 150K 阈值）。
        const int iStartBefore = iCompactStart;
        stOrch.SubmitAdhoc(QStringLiteral("asst-ac"), QStringLiteral("普通问题：继续"),
                           CTaskOrchestrator::PermAuto, QString(), nullptr);
        for (int iWait = 0; iWait < 400 && iFinished < 3; ++iWait) {
            QTest::qWait(100);
        }
        QTest::qWait(6000);   // 控制轮/命名探针收尾余量
        QCOMPARE(iCompactStart, iStartBefore);
#else
        QSKIP("非 Windows 平台跳过");
#endif // Q_OS_WIN
    }

    // ============ 2026-10-30 深链静默输出·零工具兑底补发（用户需求：执行结果改由专家轮统一输出） ============
    //   零工具执行轮（纯问答）→ deep_skip_verify：无验证轮呈现结果，静默文本必须
    //   兑底补发（否则答案因静默机制丢失）。对照：deepChainCleanupPromptsAndChainAnchor
    //   证明链成功路径静默丢弃+验证轮终答统一外显。
    void deepChainMutedFlushOnSkipVerify() {
#ifdef Q_OS_WIN
        const QString sNode = QStandardPaths::findExecutable(QStringLiteral("node"));
        if (sNode.isEmpty()) {
            QSKIP("本机无 node，跳过 stub CLI 深度链用例");
        }
        QTemporaryDir oTmp;
        QVERIFY(oTmp.isValid());
        const QString sProj = oTmp.path() + QStringLiteral("/proj");
        QDir().mkpath(sProj + QStringLiteral("/.autodev"));
        const QString sRoot = oTmp.path() + QStringLiteral("/HermesHarness");
        QVERIFY(QDir().mkpath(sRoot + QStringLiteral("/dist")));
        {
            // 零工具分支：只出 assistant 文本+result（无 tool 事件，文本>6 字防确认语
            //   纠偏 nudge）→ 执行轮零工具 → deep_skip_verify → 静默文本兑底补发。
            QFile fCli(sRoot + QStringLiteral("/dist/cli.js"));
            QVERIFY(fCli.open(QIODevice::WriteOnly | QIODevice::Text));
            fCli.write(QStringLiteral(
                "let s='';process.stdin.on('data',d=>s+=d);"
                "process.stdin.on('end',()=>{setTimeout(()=>{"
                "console.log(JSON.stringify({type:'assistant',text:'直接回答：该接口在 v3 中已移除，替代方案是 XAdapter。',model:'stub-model',usage:{input:10,output:5}}));"
                "console.log(JSON.stringify({type:'result',subtype:'success',sessionId:'stub-skip-1',text:'直接回答：该接口在 v3 中已移除，替代方案是 XAdapter。'}));"
                "},300);});")
                .toUtf8());
            fCli.close();
        }
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendHermes);
        CHermesRunner::SetHermesRoot(sRoot);
        CHermesRunner::SetHermesNodePath(sNode);
        CHermesRunner::SetHermesModel(QStringLiteral("stub-model"));
        CHermesRunner::SetHermesApiKey(QStringLiteral("sk-stub"));
        CHermesRunner::SetHermesBaseUrl(QStringLiteral("http://stub:9000"));
        CHermesRunner::SetHermesHomeOverride(oTmp.path() + QStringLiteral("/home"));
        CProjectManager stPm(nullptr);
        QVERIFY(stPm.Open(sProj));
        CTaskOrchestrator stOrch(&stPm);
        CTaskOrchestrator::SetAdhocDeepOverride(1);
        int iFinished = 0;
        QStringList aEvents;
        QStringList aTexts;
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocFinished,
                         [&](const QString&) { ++iFinished; });
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocEvent,
                         [&](const QString&, const QString& sKind, const QString&) {
                             aEvents << sKind; });
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocAssistantText,
                         [&](const QString&, const QString& sText) { aTexts << sText; });
        stOrch.SubmitAdhoc(QStringLiteral("asst-skip"), QStringLiteral("实现播放防抖功能"),
                           CTaskOrchestrator::PermAuto, QString(), nullptr);
        for (int iWait = 0; iWait < 800 && iFinished < 1; ++iWait) {
            QTest::qWait(100);
        }
        QCOMPARE(iFinished, 1);
        QVERIFY(aEvents.contains(QStringLiteral("deep_skip_verify")));
        // 规划轮压缩上屏 1 次（DeepPlan 分支）+ 零工具兑底补发 1 次（FlushDeepMuted）
        //   ——执行轮答案不因静默机制丢失。
        QCOMPARE(aTexts.join(QLatin1Char('\n')).count(QStringLiteral("直接回答")), 2);
        CTaskOrchestrator::SetAdhocDeepOverride(-1);
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendClaude);
        CHermesRunner::SetHermesRoot(QString());
        CHermesRunner::SetHermesNodePath(QString());
        CHermesRunner::SetHermesHomeOverride(QString());
#else
        QSKIP("非 Windows 平台跳过");
#endif // Q_OS_WIN
    }

    // ============ 2026-11-11 死结护栏：回炉无进展×裸「继续」拦截（GitLab 实害回归） ============
    //   实害：GitLab 工程 Docker 托盘修复任务，验收含「用户目检/拖拽」项 → 验证
    //   恒 FAIL → 回炉轮零变更 → deep_noprogress 终止 → 用户发「继续」→ 重启一条
    //   注定同样终局的链……5 次「继续」=5 轮全空转，还逼出 Agent「连续继续=授权
    //   重装 Docker」的危险升级。护栏：noprogress 置位 bDeepWaitUser → 裸「继续」
    //   被 SubmitAdhoc 拦下（wait_user_hold，不消耗轮次）；「仍然继续」显式确认
    //   放行一轮（wait_user_release）；再无进展再次置位。
    void deepNoProgressWaitUserGate() {
#ifdef Q_OS_WIN
        const QString sNode = QStandardPaths::findExecutable(QStringLiteral("node"));
        if (sNode.isEmpty()) {
            QSKIP("本机无 node，跳过 stub CLI 死结护栏用例");
        }
        QTemporaryDir oTmp;
        QVERIFY(oTmp.isValid());
        const QString sProj = oTmp.path() + QStringLiteral("/proj");
        QDir().mkpath(sProj + QStringLiteral("/.autodev"));
        // 预置一个真实源文件：回炉无进展检测用工作区指纹（空工程返回空串会跳过
        //   检测，永远到不了 noprogress）；stub 工具事件不真写盘 → 修复轮零变更。
        {
            QFile fSeed(sProj + QStringLiteral("/src.cpp"));
            QVERIFY(fSeed.open(QIODevice::WriteOnly | QIODevice::Text));
            fSeed.write("int main() { return 0; }\n");
            fSeed.close();
        }
        const QString sRoot = oTmp.path() + QStringLiteral("/HermesHarness");
        QVERIFY(QDir().mkpath(sRoot + QStringLiteral("/dist")));
        const QString sLog = oTmp.path() + QStringLiteral("/noprogress_calls.log");
        {
            QFile fCli(sRoot + QStringLiteral("/dist/cli.js"));
            QVERIFY(fCli.open(QIODevice::WriteOnly | QIODevice::Text));
            // 分支：验证轮→恒 FAIL（归因用户动作，非环境词）；修复/执行轮→工具声明
            //   （不真写盘）+result；规划轮→计划。两链各 5 次调用。
            fCli.write(QStringLiteral(
                "let s='';process.stdin.on('data',d=>s+=d);"
                "process.stdin.on('end',()=>{"
                "require('fs').appendFileSync(%1,'===\\n'+s+'\\n');"
                "setTimeout(()=>{"
                "if(s.includes('验证轮')){"
                "console.log(JSON.stringify({type:'assistant',text:'（过程稿）逐项核对：工程文件零变更。\\nVERIFY:FAIL',model:'stub-model',usage:{input:10,output:5}}));"
                "console.log(JSON.stringify({type:'result',subtype:'success',sessionId:'stub-np-1',text:'【需求对照】\\n1. 实现登录功能 → ⭕未验证：托盘图标需用户手动拖拽确认（程序化路径已穷尽）\\n【改动摘要】无新增改动。\\n【验证结论】等待用户手动操作后复验。\\nVERIFY:FAIL'}));"
                "}else if(s.includes('修复轮')){"
                "console.log(JSON.stringify({type:'tool',tool:'Edit',input:{file_path:'a.cpp'}}));"
                "console.log(JSON.stringify({type:'assistant',text:'已检查现有改动：无需新增修改。',model:'stub-model',usage:{input:20,output:8}}));"
                "console.log(JSON.stringify({type:'result',subtype:'success',sessionId:'stub-np-1',text:'修复检查报告：现有改动已覆盖需求，无新增修改项。'}));"
                "}else if(s.includes('规划轮')){"
                "console.log(JSON.stringify({type:'assistant',text:'规划中：先读工程相关文件…',model:'stub-model',usage:{input:10,output:5}}));"
                "console.log(JSON.stringify({type:'result',subtype:'success',sessionId:'stub-np-1',text:'## 目标\\n实现X\\n## 需求清单\\n1. 实现登录功能\\n## 实施步骤\\n1. 改 a.cpp\\n## 验收标准\\n1. 工程可编译'}));"
                "}else{"
                "console.log(JSON.stringify({type:'tool',tool:'Edit',input:{file_path:'a.cpp'}}));"
                "console.log(JSON.stringify({type:'assistant',text:'已按计划完成实现：a.cpp 新增登录拦截',model:'stub-model',usage:{input:20,output:8}}));"
                "console.log(JSON.stringify({type:'result',subtype:'success',sessionId:'stub-np-1',text:'实施报告：1) a.cpp 新增登录拦截；无遗留问题。'}));"
                "}"
                "},300);"
                "});")
                .arg(QStringLiteral("'") + sLog + QStringLiteral("'"))
                .toUtf8());
            fCli.close();
        }
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendHermes);
        CHermesRunner::SetHermesRoot(sRoot);
        CHermesRunner::SetHermesNodePath(sNode);
        CHermesRunner::SetHermesModel(QStringLiteral("stub-model"));
        CHermesRunner::SetHermesApiKey(QStringLiteral("sk-stub"));
        CHermesRunner::SetHermesBaseUrl(QStringLiteral("http://stub:9000"));
        CHermesRunner::SetHermesHomeOverride(oTmp.path() + QStringLiteral("/home"));

        CProjectManager stPm(nullptr);
        QVERIFY(stPm.Open(sProj));
        CTaskOrchestrator stOrch(&stPm);
        CTaskOrchestrator::SetAdhocDeepOverride(1);
        int iFinished = 0;
        QStringList aEvents;
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocFinished,
                         [&](const QString&) { ++iFinished; });
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocEvent,
                         [&](const QString&, const QString& sKind, const QString&) {
                             aEvents << sKind; });

        // 链 1：规划→执行→验证FAIL→修复→验证FAIL→指纹相同→noprogress 终止。
        stOrch.SubmitAdhoc(QStringLiteral("asst-np"), QStringLiteral("实现登录功能"),
                           CTaskOrchestrator::PermAuto, QString(), nullptr);
        for (int iWait = 0; iWait < 800 && iFinished < 1; ++iWait) {
            QTest::qWait(100);
        }
        QCOMPARE(iFinished, 1);
        QVERIFY(aEvents.contains(QStringLiteral("deep_noprogress")));

        QFile fLog(sLog);
        QVERIFY(fLog.open(QIODevice::ReadOnly));
        const QString sCalls1 = QString::fromUtf8(fLog.readAll());
        fLog.close();
        QCOMPARE(sCalls1.count(QStringLiteral("===")), 5);   // 规划/执行/验证/修复/验证

        // 裸「继续」：被拦（同步返回，无新 stub 调用、无新链）。
        stOrch.SubmitAdhoc(QStringLiteral("asst-np"), QStringLiteral("继续"),
                           CTaskOrchestrator::PermAuto, QString(), nullptr);
        QCOMPARE(iFinished, 2);   // 拦截分支同步 emit sigAdhocFinished（归零面板运行态）
        QVERIFY(aEvents.contains(QStringLiteral("wait_user_hold")));
        QTest::qWait(600);   // 确认无新调用（被拦指令未起轮）
        QVERIFY(fLog.open(QIODevice::ReadOnly));
        QCOMPARE(QString::fromUtf8(fLog.readAll()).count(QStringLiteral("===")), 5);
        fLog.close();

        // 「仍然继续」：显式确认放行 → 重跑一整链 → 仍无进展 → 再次 noprogress。
        stOrch.SubmitAdhoc(QStringLiteral("asst-np"), QStringLiteral("仍然继续"),
                           CTaskOrchestrator::PermAuto, QString(), nullptr);
        QVERIFY(aEvents.contains(QStringLiteral("wait_user_release")));
        for (int iWait = 0; iWait < 800 && iFinished < 3; ++iWait) {
            QTest::qWait(100);
        }
        QCOMPARE(iFinished, 3);
        QCOMPARE(aEvents.count(QStringLiteral("deep_noprogress")), 2);
        QCOMPARE(aEvents.count(QStringLiteral("wait_user_hold")), 1);
        QVERIFY(fLog.open(QIODevice::ReadOnly));
        QCOMPARE(QString::fromUtf8(fLog.readAll()).count(QStringLiteral("===")), 10);
        fLog.close();

        CTaskOrchestrator::SetAdhocDeepOverride(-1);
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendClaude);
        CHermesRunner::SetHermesRoot(QString());
        CHermesRunner::SetHermesNodePath(QString());
        CHermesRunner::SetHermesHomeOverride(QString());
#else
        QSKIP("非 Windows 平台跳过");
#endif // Q_OS_WIN
    }

    // ============ 2026-11-07 改进计划 §1：验证环境阻塞 → 0 回炉（HarnessAgent 实害回归） ============
    //   断 WSL 现场：验证轮全部条目⭕未验证且归因环境 → deep_env_blocked 终结，
    //   不回炉不重启；验证报告（环境阻塞清单）外显交用户。
    void deepChainEnvBlockedStopsRetry() {
#ifdef Q_OS_WIN
        const QString sNode = QStandardPaths::findExecutable(QStringLiteral("node"));
        if (sNode.isEmpty()) {
            QSKIP("本机无 node，跳过 stub CLI 环境阻塞用例");
        }
        QTemporaryDir oTmp;
        QVERIFY(oTmp.isValid());
        const QString sProj = oTmp.path() + QStringLiteral("/proj");
        QDir().mkpath(sProj + QStringLiteral("/.autodev"));
        const QString sRoot = oTmp.path() + QStringLiteral("/HermesHarness");
        QVERIFY(QDir().mkpath(sRoot + QStringLiteral("/dist")));
        const QString sLog = oTmp.path() + QStringLiteral("/envblk_calls.log");
        {
            QFile fCli(sRoot + QStringLiteral("/dist/cli.js"));
            QVERIFY(fCli.open(QIODevice::WriteOnly | QIODevice::Text));
            fCli.write(QStringLiteral(
                "let s='';let n=0;process.stdin.on('data',d=>s+=d);"
                "process.stdin.on('end',()=>{"
                "require('fs').appendFileSync(%1,'==='+(++n)+'===\\n'+s+'\\n');"
                "setTimeout(()=>{"
                "if(s.includes('规划轮')){"
                "console.log(JSON.stringify({type:'assistant',text:'规划中：先看需求与工程结构…',model:'stub-model',usage:{input:10,output:5}}));"
                "console.log(JSON.stringify({type:'result',subtype:'success',sessionId:'stub-env-1',"
                "text:'## 目标\\n实现X\\n## 需求清单\\n1. 调整Tab页宽度\\n## 验收标准\\n1. 编译零错误'}));"
                "}else if(s.includes('验证轮')){"
                "console.log(JSON.stringify({type:'tool',tool:'Bash',input:{command:'cmake --build build'}}));"
                "console.log(JSON.stringify({type:'assistant',text:'（过程稿）尝试编译验证…',model:'stub-model',usage:{input:10,output:5}}));"
                "console.log(JSON.stringify({type:'result',subtype:'success',sessionId:'stub-env-1',"
                "text:'【需求对照】\\n1. 调整Tab页宽度 → ⭕未验证：执行通道不可用，bash 报 WSL 错误无法执行\\n【改动摘要】已改代码（静态核对）。\\n【验证结论】无法运行任何命令（WSL 缺失）\\nVERIFY:FAIL: 环境阻塞，全部条目未验证'}));"
                "}else{"
                "console.log(JSON.stringify({type:'tool',tool:'Edit',input:{file_path:'a.cpp'}}));"
                "console.log(JSON.stringify({type:'assistant',text:'已按计划修改 a.cpp 宽度变量。',model:'stub-model',usage:{input:20,output:8}}));"
                "console.log(JSON.stringify({type:'result',subtype:'success',sessionId:'stub-env-1',"
                "text:'实施报告：已改 a.cpp 宽度变量。'}));"
                "}"
                "},300);"
                "});")
                .arg(QStringLiteral("'") + sLog + QStringLiteral("'"))
                .toUtf8());
            fCli.close();
        }
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendHermes);
        CHermesRunner::SetHermesRoot(sRoot);
        CHermesRunner::SetHermesNodePath(sNode);
        CHermesRunner::SetHermesModel(QStringLiteral("stub-model"));
        CHermesRunner::SetHermesApiKey(QStringLiteral("sk-stub"));
        CHermesRunner::SetHermesBaseUrl(QStringLiteral("http://stub:9000"));
        CHermesRunner::SetHermesHomeOverride(oTmp.path() + QStringLiteral("/home"));
        CProjectManager stPm(nullptr);
        QVERIFY(stPm.Open(sProj));
        CTaskOrchestrator stOrch(&stPm);
        CTaskOrchestrator::SetAdhocDeepOverride(1);
        int iFinished = 0;
        QStringList aEvents;
        QStringList aTexts;
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocFinished,
                         [&](const QString&) { ++iFinished; });
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocEvent,
                         [&](const QString&, const QString& sKind, const QString&) {
                             aEvents << sKind; });
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocAssistantText,
                         [&](const QString&, const QString& sText) { aTexts << sText; });
        stOrch.SubmitAdhoc(QStringLiteral("asst-envblk"),
                           QStringLiteral("调整Tab页宽度并编译验证"),
                           CTaskOrchestrator::PermAuto, QString(), nullptr);
        for (int iWait = 0; iWait < 800 && iFinished < 1; ++iWait) {
            QTest::qWait(100);
        }
        QCOMPARE(iFinished, 1);
        // 零回炉零重启：环境阻塞终结（验收标准 1）。
        QVERIFY2(!aEvents.contains(QStringLiteral("deep_retry")),
                 "环境阻塞不得触发回炉");
        QVERIFY2(!aEvents.contains(QStringLiteral("deep_restart")),
                 "环境阻塞不得触发深度链重启");
        QVERIFY(aEvents.contains(QStringLiteral("deep_env_blocked")));
        // 验证报告（含环境阻塞清单）外显交用户。
        QVERIFY(aTexts.join(QLatin1Char('\n')).contains(QStringLiteral("⭕未验证")));
        // stub 恰 3 次调用：规划/执行/验证——无修复轮（回炉被拦）。日志每条头部
        //   形如 ===1===(\d 递增)，按行锚计数。
        QFile fLog(sLog);
        QVERIFY(fLog.open(QIODevice::ReadOnly));
        const QString sCalls = QString::fromUtf8(fLog.readAll());
        fLog.close();
        static const QRegularExpression reCallMark(
            QStringLiteral("(?m)^===\\d+===$"));
        qint64 iCallMarks = 0;
        auto itM = reCallMark.globalMatch(sCalls);
        while (itM.hasNext()) {
            itM.next();
            ++iCallMarks;
        }
        QCOMPARE(int(iCallMarks), 3);
        QVERIFY2(!sCalls.contains(QStringLiteral("修复轮")),
                 "环境阻塞链不应进入修复轮");
        CTaskOrchestrator::SetAdhocDeepOverride(-1);
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendClaude);
        CHermesRunner::SetHermesRoot(QString());
        CHermesRunner::SetHermesNodePath(QString());
        CHermesRunner::SetHermesHomeOverride(QString());
#else
        QSKIP("非 Windows 平台跳过");
#endif // Q_OS_WIN
    }

    void taskChainIdleSemantics() {
#ifdef Q_OS_WIN
        // 2026-10-30 任务运行态孤儿看门狗配套：IsTaskChainIdle 语义锁死——助手会话
        //   与任务推进链正交（助手在跑而任务链静止仍属任务悬挂，不得因助手活跃把
        //   链误判为忙，否则孤儿任务永远检测不到）；空闲基线=true。
        const QString sNode = QStandardPaths::findExecutable(QStringLiteral("node"));
        if (sNode.isEmpty()) {
            QSKIP("本机无 node，跳过 stub CLI 任务链静止用例");
        }
        QTemporaryDir oTmp;
        QVERIFY(oTmp.isValid());
        const QString sProj = oTmp.path() + QStringLiteral("/proj");
        QDir().mkpath(sProj + QStringLiteral("/.autodev"));
        const QString sRoot = oTmp.path() + QStringLiteral("/HermesHarness");
        QVERIFY(QDir().mkpath(sRoot + QStringLiteral("/dist")));
        {
            // 慢 stub：2s 后回 result，保轮次窗口稳定可观测。
            QFile fCli(sRoot + QStringLiteral("/dist/cli.js"));
            QVERIFY(fCli.open(QIODevice::WriteOnly | QIODevice::Text));
            fCli.write(QStringLiteral(
                "let s='';process.stdin.on('data',d=>s+=d);"
                "process.stdin.on('end',()=>{setTimeout(()=>{"
                "console.log(JSON.stringify({type:'session',sessionId:'stub-idle-1'}));"
                "console.log(JSON.stringify({type:'assistant',text:'stub',"
                "model:'stub-model',usage:{input:10,output:5}}));"
                "console.log(JSON.stringify({type:'result',subtype:'success',"
                "sessionId:'stub-idle-1',text:'已完成'}));"
                "},2000);});")
                .toUtf8());
            fCli.close();
        }
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendHermes);
        CHermesRunner::SetHermesRoot(sRoot);
        CHermesRunner::SetHermesNodePath(sNode);
        CHermesRunner::SetHermesModel(QStringLiteral("stub-model"));
        CHermesRunner::SetHermesApiKey(QStringLiteral("sk-stub"));
        CHermesRunner::SetHermesBaseUrl(QStringLiteral("http://stub:9000"));
        CHermesRunner::SetHermesHomeOverride(oTmp.path() + QStringLiteral("/home"));
        CTaskOrchestrator::SetAdhocDeepOverride(0);

        CProjectManager stPm(nullptr);
        QVERIFY(stPm.Open(sProj));
        CTaskOrchestrator stOrch(&stPm);
        QVERIFY(stOrch.IsTaskChainIdle());   // 空闲基线：无任务/无 runner/无备份
        QVERIFY(!stOrch.IsRunnerBusy());

        int iFinished = 0;
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocFinished,
                         [&](const QString&) { ++iFinished; });
        stOrch.SubmitAdhoc(QStringLiteral("asst-idle"), QStringLiteral("检查任务链静止判定"),
                           CTaskOrchestrator::PermAuto, QString(), nullptr);
        // 轮进行中（慢 stub 2s）：助手在跑 ≠ 任务链忙——正交语义不得回退。
        QTest::qWait(800);
        QVERIFY(stOrch.IsAnyAdhocRunning());
        QVERIFY(stOrch.IsTaskChainIdle());
        for (int iWait = 0; iWait < 80 && iFinished < 1; ++iWait) {
            QTest::qWait(100);
        }
        QCOMPARE(iFinished, 1);
        QVERIFY(stOrch.IsTaskChainIdle());   // 轮结束：回到静止

        CTaskOrchestrator::SetAdhocDeepOverride(-1);
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendClaude);
        CHermesRunner::SetHermesRoot(QString());
        CHermesRunner::SetHermesNodePath(QString());
        CHermesRunner::SetHermesHomeOverride(QString());
#else
        QSKIP("非 Windows 平台跳过");
#endif // Q_OS_WIN
    }

    void testDeepVerdictParse() {
        // ① 标准末行 PASS（含前置证据正文）。
        QCOMPARE(CTaskOrchestrator::ParseDeepVerdict(
            QStringLiteral("逐项核对通过。\ncmake --build ok\nVERIFY:PASS")), 1);
        // ② 标准 FAIL + 同行原因提取。
        QString sReasons;
        QCOMPARE(CTaskOrchestrator::ParseDeepVerdict(
            QStringLiteral("VERIFY:FAIL: 1) main.cpp 未包含头文件; 2) 测试未跑"),
            &sReasons), 0);
        QVERIFY(sReasons.contains(QStringLiteral("main.cpp")));
        QVERIFY(sReasons.contains(QStringLiteral("测试未跑")));
        // ③ FAIL 优先：原因文本里出现 passed 字样不得误判 PASS。
        QCOMPARE(CTaskOrchestrator::ParseDeepVerdict(
            QStringLiteral("VERIFY:FAIL: 部分用例 passed 但整体未达标")), 0);
        // ④ 大小写/冒号前后空白容错。
        QCOMPARE(CTaskOrchestrator::ParseDeepVerdict(
            QStringLiteral("verify : pass")), 1);
        // ⑤ 中文冒号分隔的 FAIL 原因。
        QString sZh;
        QCOMPARE(CTaskOrchestrator::ParseDeepVerdict(
            QStringLiteral("VERIFY:FAIL：编译错误 2 个"), &sZh), 0);
        QVERIFY(sZh.contains(QStringLiteral("编译错误")));
        // ⑥ 无判定行 / 空文本 → -1。
        QCOMPARE(CTaskOrchestrator::ParseDeepVerdict(
            QStringLiteral("全部通过，无问题")), -1);
        QCOMPARE(CTaskOrchestrator::ParseDeepVerdict(QString()), -1);
    }

    void testDeepCriteriaExtract() {
        const QString sPlan = QStringLiteral(
            "## 目标\n修复标题栏。\n\n## 实施步骤\n1. 改 CTitleBar.cpp\n\n"
            "## 验收标准\n1. 编译零错误\n2. 标题显示工程名\n\n## 其他\n占位");
        const QString sCrit = CTaskOrchestrator::ExtractDeepCriteria(sPlan);
        QVERIFY(sCrit.contains(QStringLiteral("编译零错误")));
        QVERIFY(sCrit.contains(QStringLiteral("标题显示工程名")));
        QVERIFY(!sCrit.contains(QStringLiteral("CTitleBar")));   // 不含实施步骤段
        QVERIFY(!sCrit.contains(QStringLiteral("占位")));        // 不含后续标题段
        // 缺验收标准段 → 回退整份计划。
        QVERIFY(CTaskOrchestrator::ExtractDeepCriteria(
            QStringLiteral("## 目标\n只写目标")).contains(QStringLiteral("只写目标")));
        // 空规划 → 占位提示（验证轮仍有可用输入）。
        QVERIFY(!CTaskOrchestrator::ExtractDeepCriteria(QString()).isEmpty());
        // 超长恒截 2000。
        const QString sLong = QStringLiteral("## 验收标准\n1. ")
            + QString(QStringLiteral("x")).repeated(5000);
        QVERIFY(CTaskOrchestrator::ExtractDeepCriteria(sLong).size() <= 2000);
    }

    void testDeepSectionExtract() {
        // 2026-11-02 需求对照：ExtractDeepSection 通用段体提取（需求清单/验收标准
        //   共用；段缺失/空体 → 空串由调用方回退，ExtractDeepCriteria 兼容包装不变）。
        const QString sPlan = QStringLiteral(
            "## 目标\n实现登录。\n\n## 需求清单\n1. 登录窗口\n2. 密码校验\n\n"
            "## 实施步骤\n1. 改 a.cpp\n\n## 验收标准\n1. 编译零错误");
        const QString sReqs = CTaskOrchestrator::ExtractDeepSection(
            sPlan, QStringLiteral("需求清单"));
        QVERIFY(sReqs.contains(QStringLiteral("登录窗口")));
        QVERIFY(sReqs.contains(QStringLiteral("密码校验")));
        QVERIFY(!sReqs.contains(QStringLiteral("实施步骤")));   // 到下一 ## 截断
        QVERIFY(!sReqs.contains(QStringLiteral("编译零错误")));
        // 段缺失 → 空串（调用方回退，不越俎代庖）。
        QVERIFY(CTaskOrchestrator::ExtractDeepSection(
            sPlan, QStringLiteral("风险")).isEmpty());
        QVERIFY(CTaskOrchestrator::ExtractDeepSection(QString(),
                     QStringLiteral("需求清单")).isEmpty());
        QVERIFY(CTaskOrchestrator::ExtractDeepSection(sPlan, QString()).isEmpty());
        // 段体空（仅标题） → 空串。
        QVERIFY(CTaskOrchestrator::ExtractDeepSection(
            QStringLiteral("## 需求清单\n\n## 目标\nx"),
            QStringLiteral("需求清单")).isEmpty());
        // 标题 # 前缀容忍（0..3 个）与两侧空白。
        QVERIFY(CTaskOrchestrator::ExtractDeepSection(
            QStringLiteral("### 需求清单 \n- 条目A\n\n## 后续"),
            QStringLiteral("需求清单")).contains(QStringLiteral("条目A")));
    }

    // ============ 2026-11-07 改进计划 §1A/§1C：验证失败分类 + 工作区指纹 ============
    void testClassifyVerifyFailure() {
        using K = CTaskOrchestrator::EVerifyFailKind;
        // ① 环境阻塞典型现场（HarnessAgent WSL 空转）：全部非✅条目归因环境 → EnvBlocked。
        const QString sEnv = QStringLiteral(
            "【需求对照】\n"
            "1. 调整Tab页宽度 → ⭕未验证：执行通道不可用，bash 无法运行（WSL 错误）\n"
            "2. 编译验证 → ⭕未验证：环境故障，无法执行编译命令\n"
            "【改动摘要】已改 CTitleBar.cpp\n"
            "【验证结论】未能运行任何命令\n"
            "VERIFY:FAIL: 全部条目未验证（环境）");
        QCOMPARE(CTaskOrchestrator::ClassifyVerifyFailure(sEnv, false), K::EnvBlocked);
        QCOMPARE(CTaskOrchestrator::ClassifyVerifyFailure(sEnv, true), K::EnvBlocked);
        // ② 代码缺陷典型现场：❌/⚠️ 条目归因实现问题 → CodeDefect（回炉有价值）。
        const QString sDefect = QStringLiteral(
            "【需求对照】\n"
            "1. Tab页宽度调整 → ❌未完成：修改的变量未被布局引用，宽度未变\n"
            "2. 持久化 → ⚠️部分完成：保存了但未加载\n"
            "VERIFY:FAIL: 2 项未达标");
        QCOMPARE(CTaskOrchestrator::ClassifyVerifyFailure(sDefect, false), K::CodeDefect);
        // 有环境证据也不偏置（有结构时只看条目：真缺陷必回炉）。
        QCOMPARE(CTaskOrchestrator::ClassifyVerifyFailure(sDefect, true), K::CodeDefect);
        // ③ 混合：一条环境一条真缺陷 → CodeDefect（缺陷驱动回炉，环境项验证轮自行重判）。
        const QString sMixed = QStringLiteral(
            "【需求对照】\n"
            "1. 改宽度 → ❌未完成：代码遗漏调用\n"
            "2. 运行验证 → ⭕未验证：WSL 无法启动\n"
            "VERIFY:FAIL: 1/2");
        QCOMPARE(CTaskOrchestrator::ClassifyVerifyFailure(sMixed, false), K::CodeDefect);
        // ④ 无【需求对照】结构退化：环境词且无缺陷词 → EnvBlocked。
        const QString sFree = QStringLiteral(
            "验证无法执行：shell 不可用（WSL 缺失），所有命令均失败\nVERIFY:FAIL: 环境");
        QCOMPARE(CTaskOrchestrator::ClassifyVerifyFailure(sFree, false), K::EnvBlocked);
        // 退化时无环境词但有缺陷词 → CodeDefect。
        const QString sFree2 = QStringLiteral(
            "结论：断言失败，行为不符预期\nVERIFY:FAIL: 缺陷");
        QCOMPARE(CTaskOrchestrator::ClassifyVerifyFailure(sFree2, false), K::CodeDefect);
        // ⑤ 退化时仅靠会话硬证据（探针坏/工具结果连错）也可判 EnvBlocked。
        const QString sNoMark = QStringLiteral("验证结论：未按格式输出\n");
        QCOMPARE(CTaskOrchestrator::ClassifyVerifyFailure(sNoMark, true), K::EnvBlocked);
        QCOMPARE(CTaskOrchestrator::ClassifyVerifyFailure(sNoMark, false), K::CodeDefect);
        // ⑥ 空报告 → 保守 CodeDefect。
        QCOMPARE(CTaskOrchestrator::ClassifyVerifyFailure(QString(), true), K::CodeDefect);
        // ⑦ 全✅条目（格式异常却判 FAIL）→ 退化整文规则，无环境词 → CodeDefect。
        const QString sAllPass = QStringLiteral(
            "【需求对照】\n1. 改宽度 → ✅已完成：代码已改并静态核对\n"
            "【验证结论】静态核对通过\nVERIFY:FAIL: 判定异常");
        QCOMPARE(CTaskOrchestrator::ClassifyVerifyFailure(sAllPass, false), K::CodeDefect);
    }

    void testDeepWorkspaceFingerprint() {
        // 指纹三性：稳定性（不变时一致）/敏感性（变更即变）/排除性（build 等目录变更不算）。
        QTemporaryDir oDir;
        QVERIFY(oDir.isValid());
        const QString sRoot = oDir.path();
        QFile(sRoot + QStringLiteral("/main.cpp"))
            .open(QIODevice::WriteOnly);
        QDir().mkpath(sRoot + QStringLiteral("/src"));
        QFile(sRoot + QStringLiteral("/src/util.cpp"))
            .open(QIODevice::WriteOnly);
        const QString sFpA = CTaskOrchestrator::DeepWorkspaceFingerprint(sRoot);
        QVERIFY(!sFpA.isEmpty());
        // 不变 → 一致（稳定）。
        QCOMPARE(CTaskOrchestrator::DeepWorkspaceFingerprint(sRoot), sFpA);
        // 内容变更（mtime 变）→ 不一致（敏感）。
        QFile f(sRoot + QStringLiteral("/src/util.cpp"));
        f.open(QIODevice::WriteOnly | QIODevice::Append);
        f.write("x");
        f.close();
        // 同秒 mtime 粒度风险：主动校 mtime 后写（保 ms 粒度差）。
        QFile::setPermissions(sRoot + QStringLiteral("/src/util.cpp"),
                              QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        const QString sFpB = CTaskOrchestrator::DeepWorkspaceFingerprint(sRoot);
        QVERIFY(sFpB != sFpA);
        // 排除目录（build）内变更 → 指纹不变（验证轮临时产物不干扰无进展检测）。
        QDir().mkpath(sRoot + QStringLiteral("/build"));
        QFile(sRoot + QStringLiteral("/build/junk.obj"))
            .open(QIODevice::WriteOnly);
        QCOMPARE(CTaskOrchestrator::DeepWorkspaceFingerprint(sRoot), sFpB);
        // 隐藏目录同理。
        QDir().mkpath(sRoot + QStringLiteral("/.git"));
        QFile(sRoot + QStringLiteral("/.git/index"))
            .open(QIODevice::WriteOnly);
        QCOMPARE(CTaskOrchestrator::DeepWorkspaceFingerprint(sRoot), sFpB);
        // 根不存在/空根 → 空串（调用方跳过检测）。
        QVERIFY(CTaskOrchestrator::DeepWorkspaceFingerprint(QString()).isEmpty());
        QVERIFY(CTaskOrchestrator::DeepWorkspaceFingerprint(
            sRoot + QStringLiteral("/__none__")).isEmpty());
    }

    void testExecChannelProbeDecode() {
        // 2026-11-07 §1B/§1D：探针结构 + 子进程容错解码纯函数。
        // 解码：ASCII 原样；合法 UTF-8 优先；GBK 字节回退 GB18030。
        QCOMPARE(CAgentRunnerBase::DecodeSubprocessText(QByteArray("ok")),
                 QStringLiteral("ok"));
        const QString sZh = QStringLiteral("适用于 Linux 的 Windows 子系统");
#ifdef Q_OS_WIN
        // GBK 字节（非 UTF-8）：用 Windows API 反向构造（与被测实现同源编码 54936），
        //   应解出中文而非 ??? 乱码。
        const int nMb = WideCharToMultiByte(54936, 0,
            reinterpret_cast<const wchar_t*>(sZh.utf16()), sZh.size(),
            nullptr, 0, nullptr, nullptr);
        QByteArray aGbk(nMb, Qt::Uninitialized);
        WideCharToMultiByte(54936, 0,
            reinterpret_cast<const wchar_t*>(sZh.utf16()), sZh.size(),
            aGbk.data(), nMb, nullptr, nullptr);

        QVERIFY(!aGbk.isEmpty());
        const QString sDec = CAgentRunnerBase::DecodeSubprocessText(aGbk);
        QVERIFY2(sDec == sZh,
                 qPrintable(QStringLiteral("GB18030 解码回退失败: %1").arg(sDec)));
#endif
        // 合法 UTF-8 中文原样。
        QCOMPARE(CAgentRunnerBase::DecodeSubprocessText(sZh.toUtf8()), sZh);
        // 探针缓存只读口径：未探测时 bKnown=false（不触发真探测——测试环境无 bash
        //   也可跑）；已探过则 bKnown=true。仅断言不崩，不锁机器态。
        const auto st = CAgentRunnerBase::ExecChannelCached();
        Q_UNUSED(st);
    }

    // ============ 2026.10.02 专家模式查询跳过 + 辅助轮输出压缩 ============
    void testDeepQueryPromptHeuristic() {
        // ① 查询类（问句/查询动词）→ true：跳过深度链。
        QVERIFY(CTaskOrchestrator::IsAdhocQueryPrompt(
            QStringLiteral("这个文件是干什么的？")));
        QVERIFY(CTaskOrchestrator::IsAdhocQueryPrompt(
            QStringLiteral("帮我看看为什么编译不过")));
        QVERIFY(CTaskOrchestrator::IsAdhocQueryPrompt(
            QStringLiteral("XX 和 YY 的区别是什么")));
        QVERIFY(CTaskOrchestrator::IsAdhocQueryPrompt(
            QStringLiteral("分析一下这个函数的作用")));
        QVERIFY(CTaskOrchestrator::IsAdhocQueryPrompt(
            QStringLiteral("目前支持哪些模型")));
        QVERIFY(CTaskOrchestrator::IsAdhocQueryPrompt(
            QStringLiteral("解释一下这个配置项的用法")));
        // ② 改码类（含改码动词）→ false：进深度链。
        QVERIFY(!CTaskOrchestrator::IsAdhocQueryPrompt(
            QStringLiteral("修复登录页面的按钮")));
        QVERIFY(!CTaskOrchestrator::IsAdhocQueryPrompt(
            QStringLiteral("给配置增加一个开关")));
        QVERIFY(!CTaskOrchestrator::IsAdhocQueryPrompt(
            QStringLiteral("创建一个新的对话框")));
        QVERIFY(!CTaskOrchestrator::IsAdhocQueryPrompt(
            QStringLiteral("把这个函数优化一下")));
        QVERIFY(!CTaskOrchestrator::IsAdhocQueryPrompt(
            QStringLiteral("重构文件读取模块")));
        // ②b 名词化不误伤：「配置项的用法」是查询（配置不入改码表——作动词的
        //   「帮我配置模型」无查询信号仍正确判改码）。
        QVERIFY(CTaskOrchestrator::IsAdhocQueryPrompt(
            QStringLiteral("解释一下这个配置项的用法")));
        QVERIFY(!CTaskOrchestrator::IsAdhocQueryPrompt(
            QStringLiteral("帮我配置模型路由")));
        // ③ 混合句改码动词优先 → false。
        QVERIFY(!CTaskOrchestrator::IsAdhocQueryPrompt(
            QStringLiteral("解释一下然后修复这个 bug")));
        // ④ 无任何信号的中性请求/空文本 → false（保守走深度链，宁多验不漏验）。
        QVERIFY(!CTaskOrchestrator::IsAdhocQueryPrompt(
            QStringLiteral("处理这个任务")));
        QVERIFY(!CTaskOrchestrator::IsAdhocQueryPrompt(QString()));
    }

    void testDeepAckPromptHeuristic() {
        // ============ 2026-11-11 确认/收尾类跳过深度链（PixelPorter 实害） ============
        // 用户一句「我取消VMware的拉伸模式就可以了」被深度链当成新任务：规划
        //   自造 5 条需求→验证 FAIL→回炉零变更→「回炉无进展」空转 44 分钟。
        // ① 确认/收尾类 → true：跳过深度链直投纯对话。
        QVERIFY(CTaskOrchestrator::IsAdhocAckPrompt(
            QStringLiteral("我取消VMware的拉伸模式就可以了")));   // 本次实害原句
        QVERIFY(CTaskOrchestrator::IsAdhocAckPrompt(QStringLiteral("可以了")));
        QVERIFY(CTaskOrchestrator::IsAdhocAckPrompt(QStringLiteral("没问题")));
        QVERIFY(CTaskOrchestrator::IsAdhocAckPrompt(QStringLiteral("问题已经解决了")));
        QVERIFY(CTaskOrchestrator::IsAdhocAckPrompt(
            QStringLiteral("我验证过了运行正常了")));   // 无分句符号的弱信号确认
        QVERIFY(CTaskOrchestrator::IsAdhocAckPrompt(QStringLiteral("OK")));
        QVERIFY(CTaskOrchestrator::IsAdhocAckPrompt(QStringLiteral("收到")));
        QVERIFY(CTaskOrchestrator::IsAdhocAckPrompt(QStringLiteral("好的")));
        QVERIFY(CTaskOrchestrator::IsAdhocAckPrompt(QStringLiteral("修好了")));
        QVERIFY(CTaskOrchestrator::IsAdhocAckPrompt(QStringLiteral("任务完成")));
        QVERIFY(CTaskOrchestrator::IsAdhocAckPrompt(
            QStringLiteral("运行正常了")));   // 弱信号+无否定词
        // ② 复合句（分句符号，确认词只覆盖部分分句）→ false：保守放行深链/查询判定。
        QVERIFY(!CTaskOrchestrator::IsAdhocAckPrompt(
            QStringLiteral("可以了，再帮我增加一个导出按钮")));
        QVERIFY(!CTaskOrchestrator::IsAdhocAckPrompt(
            QStringLiteral("解决了。顺便问下上下文压缩是什么？")));
        // ③ 含否定/失败词 → false（还没解决 ≠ 确认）。
        QVERIFY(!CTaskOrchestrator::IsAdhocAckPrompt(QStringLiteral("还没解决")));
        QVERIFY(!CTaskOrchestrator::IsAdhocAckPrompt(QStringLiteral("没成功")));
        QVERIFY(!CTaskOrchestrator::IsAdhocAckPrompt(QStringLiteral("成功了但仍然报错")));
        // ④ 改码动词优先/复合请求 → false：混合句按改码处理；无标点复合句
        //   （「可以了然后…」）启发式不拦，由规划轮 PLAN:NOP/正常规划兜底。
        QVERIFY(!CTaskOrchestrator::IsAdhocAckPrompt(
            QStringLiteral("可以了，然后优化一下那个函数")));
        QVERIFY(!CTaskOrchestrator::IsAdhocAckPrompt(
            QStringLiteral("修复登录页面的按钮")));
        // ⑤ 查询信号（问号/查询动词）→ false：走既有查询直投路径。
        QVERIFY(!CTaskOrchestrator::IsAdhocAckPrompt(
            QStringLiteral("为什么改成这样就成功了？")));
        // ⑥ 长句/空文本 → false（长句必是实质指令）。
        QVERIFY(!CTaskOrchestrator::IsAdhocAckPrompt(QString(
            QStringLiteral("好")).repeated(50)));
        QVERIFY(!CTaskOrchestrator::IsAdhocAckPrompt(QString()));
    }

    void testDeepAuxTextCompress() {
        // ① 短文本原样返回（含首尾空白归一）。
        QCOMPARE(CTaskOrchestrator::CompressDeepAuxText(
            QStringLiteral("  短文本  ")), QStringLiteral("短文本"));
        // ② 临界值：360 字原样。
        const QString sEdge = QString(QStringLiteral("a")).repeated(360);
        QCOMPARE(CTaskOrchestrator::CompressDeepAuxText(sEdge), sEdge);
        // ③ 超长：保首 300 字 + 折叠尾注（含原始字数），总长有界。
        const QString sLong = QString(QStringLiteral("L")).repeated(5000);
        const QString sOut = CTaskOrchestrator::CompressDeepAuxText(sLong);
        QVERIFY(sOut.startsWith(QString(QStringLiteral("L")).repeated(300)));
        QVERIFY(sOut.contains(QStringLiteral("已折叠 5000 字")));
        QVERIFY(sOut.size() < 400);
        // ④ 空文本归空。
        QVERIFY(CTaskOrchestrator::CompressDeepAuxText(
            QStringLiteral("   ")).isEmpty());
    }

    // ============ 2026-11-07 提示词注入链路优化 O1~O5（《提示词注入链路分析》§4）============
    //   纯函数：O2 整轮粒度裁剪 / O3 分级压缩；stub e2e：O4 合并约束块（非 claude
    //   后端注入 user prompt 尾部，旧三块独立定界退役）+ O5 最终 prompt 落盘与
    //   prompt_map 事件（claude 系统层通道的参数级断言在 test_clauderunner）。
    void promptConstraintsHistoryShaping() {
        // ---- O3：CompressTranscriptRounds（4 轮保 3 → 首轮压缩为摘要两行）----
        {
            QStringList aL;
            aL << QStringLiteral("用户：第一轮问题")
               << QStringLiteral("助手：第一轮的完整回答正文")
               << QStringLiteral("用户：第二轮问题")
               << QStringLiteral("助手：第二轮回答")
               << QStringLiteral("用户：第三轮问题")
               << QStringLiteral("助手：第三轮回答")
               << QStringLiteral("用户：第四轮问题")
               << QStringLiteral("助手：第四轮回答");
            const QStringList aOut =
                CTaskOrchestrator::CompressTranscriptRounds(aL, 3, 120, 200);
            QVERIFY(aOut.contains(QStringLiteral("用户：第一轮问题")));
            QVERIFY(aOut.contains(
                QStringLiteral("助手（早前轮摘要）：第一轮的完整回答正文")));
            QVERIFY(aOut.contains(QStringLiteral("用户：第二轮问题")));
            QVERIFY(!aOut.contains(QStringLiteral("早前轮摘要）：第二轮回答")));
            // 截断口径：用户正文 300 字 → 压缩行有界；助手摘要取末尾省略号。
            QStringList aOne;
            aOne << QStringLiteral("用户：") + QString(QStringLiteral("问")).repeated(300)
                 << QStringLiteral("助手：") + QString(QStringLiteral("答")).repeated(400);
            const QStringList aOut1 =
                CTaskOrchestrator::CompressTranscriptRounds(aOne, 0, 120, 200);
            QCOMPARE(aOut1.size(), 2);
            QVERIFY(aOut1.at(0).size() <= 3 + 120 + 2);
            QVERIFY(aOut1.at(1).size() <= 10 + 200 + 2);   // 前缀「助手（早前轮摘要）：」10 字
            QVERIFY(aOut1.at(1).contains(QStringLiteral("…")));
        }
        // ---- O2：TrimTranscriptRounds（整轮丢最旧、轮边界对齐、单轮超限保留）----
        {
            QStringList aL;
            for (int i = 1; i <= 5; ++i) {
                aL << QStringLiteral("用户：R%1问题").arg(i)
                        + QString(QStringLiteral("x")).repeated(2990)
                   << QStringLiteral("助手：R%1回答").arg(i)
                        + QString(QStringLiteral("y")).repeated(2990);
            }
            qint64 iTotal = 0;
            for (const QString& s : aL) {
                iTotal += s.size();
            }
            QVERIFY(iTotal > 24000);   // 超出裁剪阈值即可
            CTaskOrchestrator::TrimTranscriptRounds(aL, 24000);
            QVERIFY2(aL.first().startsWith(QStringLiteral("用户：R2")),
                     "超额应整轮丢最旧（头部对齐到下一轮用户行，而非逐行残缺）");
            iTotal = 0;
            for (const QString& s : aL) {
                iTotal += s.size();
            }
            QVERIFY(iTotal <= 24000);
            // 单轮超限：不再删（保留最后一轮，同旧「至少留 1 行」守卫语义）。
            QStringList aSingle = {
                QStringLiteral("用户：唯一一轮") + QString(QStringLiteral("z")).repeated(29990),
                QStringLiteral("助手：唯一回答") + QString(QStringLiteral("w")).repeated(29990) };
            const int iBefore = aSingle.size();
            CTaskOrchestrator::TrimTranscriptRounds(aSingle, 24000);
            QCOMPARE(aSingle.size(), iBefore);
        }
#ifdef Q_OS_WIN
        // ---- O4/O5 stub e2e（hermes 非 claude：约束入 user prompt 尾部）----
        const QString sNode = QStandardPaths::findExecutable(QStringLiteral("node"));
        if (sNode.isEmpty()) {
            QSKIP("本机无 node，跳过 stub CLI 用例");
        }
        QTemporaryDir oTmp;
        QVERIFY(oTmp.isValid());
        const QString sProj = oTmp.path() + QStringLiteral("/proj");
        QDir().mkpath(sProj + QStringLiteral("/.autodev"));
        const QString sRoot = oTmp.path() + QStringLiteral("/HermesHarness");
        QVERIFY(QDir().mkpath(sRoot + QStringLiteral("/dist")));
        const QString sLog = oTmp.path() + QStringLiteral("/o15_calls.log");
        {
            QFile fCli(sRoot + QStringLiteral("/dist/cli.js"));
            QVERIFY(fCli.open(QIODevice::WriteOnly | QIODevice::Text));
            fCli.write(QStringLiteral(
                "let s='';process.stdin.on('data',d=>s+=d);"
                "process.stdin.on('end',()=>{"
                "require('fs').appendFileSync(%1,'===\\n'+s+'\\n');"
                "setTimeout(()=>{"
                "console.log(JSON.stringify({type:'assistant',text:'已完成本轮工作',"
                "model:'stub-model',usage:{input:10,output:5}}));"
                "console.log(JSON.stringify({type:'result',subtype:'success',"
                "sessionId:'stub-o15-sid',text:'本轮结果正文'}));"
                "},200);"
                "});")
                .arg(QStringLiteral("'") + sLog + QStringLiteral("'"))
                .toUtf8());
            fCli.close();
        }
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendHermes);
        CHermesRunner::SetHermesRoot(sRoot);
        CHermesRunner::SetHermesNodePath(sNode);
        CHermesRunner::SetHermesModel(QStringLiteral("stub-model"));
        CHermesRunner::SetHermesApiKey(QStringLiteral("sk-stub"));
        CHermesRunner::SetHermesBaseUrl(QStringLiteral("http://stub:9000"));
        CHermesRunner::SetHermesHomeOverride(oTmp.path() + QStringLiteral("/home"));

        CProjectManager stPm(nullptr);
        QVERIFY(stPm.Open(sProj));
        CTaskOrchestrator stOrch(&stPm);
        CTaskOrchestrator::SetAdhocDeepOverride(0);   // 关深度链，纯两轮对话
        int iFinished = 0;
        QStringList aEvents;
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocFinished,
                         [&](const QString&) { ++iFinished; });
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocEvent,
                         [&](const QString&, const QString& sKind, const QString&) {
                             aEvents << sKind; });
        const QString sAsst = QStringLiteral("asst-o15");
        stOrch.SubmitAdhoc(sAsst, QStringLiteral("第一问：查看工程结构"),
                           CTaskOrchestrator::PermAuto, QString(), nullptr);
        for (int iWait = 0; iWait < 800 && iFinished < 1; ++iWait) {
            QTest::qWait(50);
        }
        QCOMPARE(iFinished, 1);
        stOrch.SubmitAdhoc(sAsst, QStringLiteral("第二问：继续修改主逻辑"),
                           CTaskOrchestrator::PermAuto, QString(), nullptr);
        for (int iWait = 0; iWait < 800 && iFinished < 2; ++iWait) {
            QTest::qWait(50);
        }
        QCOMPARE(iFinished, 2);
        CTaskOrchestrator::SetAdhocDeepOverride(-1);

        QFile fLog(sLog);
        QVERIFY(fLog.open(QIODevice::ReadOnly));
        const QString sCalls = QString::fromUtf8(fLog.readAll());
        fLog.close();
        QCOMPARE(sCalls.count(QStringLiteral("===")), 2);
        const int iM1 = static_cast<int>(sCalls.indexOf(QStringLiteral("===")));
        const int iM2 = static_cast<int>(sCalls.lastIndexOf(QStringLiteral("===")));
        const QString sCall1 = sCalls.mid(iM1, iM2 - iM1);
        const QString sCall2 = sCalls.mid(iM2);
        // 首轮：无历史；合并约束块就位（旧三块独立定界退役）。
        QVERIFY2(!sCall1.contains(QStringLiteral("【历史对话回灌】")),
                 "首轮无会话链不应回灌历史");
        QVERIFY2(sCall1.contains(QStringLiteral("【本轮附加约束")),
                 "非 claude 后端：合并约束块应注入 user prompt 尾部");
        QVERIFY2(!sCall1.contains(QStringLiteral("【强制记录规则】")),
                 "旧三块独立定界（记录/权限/记忆）应退役为合并块");
        // 次轮：回灌历史（hermes 每轮全新会话）+ 历史含首轮问答 + 最新指令定界。
        QVERIFY2(sCall2.contains(QStringLiteral("【历史对话回灌】")),
                 "次轮应回灌历史（非原生续接后端）");
        QVERIFY2(sCall2.contains(QStringLiteral("第一问：查看工程结构")),
                 "回灌历史应含首轮用户问句");
        QVERIFY2(sCall2.contains(QStringLiteral("【最新指令】"))
                     && sCall2.contains(QStringLiteral("第二问：继续修改主逻辑")),
                 "次轮应含最新指令定界与本轮请求");
        QVERIFY2(sCall2.contains(QStringLiteral("【用户本轮请求】")),
                 "次轮应保留用户本轮请求定界");
        // O5：落盘快照 + prompt_map 事件。
        const QString sSnap =
            sProj + QStringLiteral("/.autodev/last_prompt_asst-o15.txt");
        QFile fSnap(sSnap);
        QVERIFY2(fSnap.open(QIODevice::ReadOnly),
                 "最终 prompt 应落盘 .autodev/last_prompt_<id8>.txt");
        const QString sSnapText = QString::fromUtf8(fSnap.readAll());
        fSnap.close();
        QVERIFY(sSnapText.contains(QStringLiteral("【历史对话回灌】")));
        QVERIFY(sSnapText.contains(QStringLiteral("【本轮附加约束")));
        QVERIFY2(aEvents.count(QStringLiteral("prompt_map")) >= 2,
                 "每轮应发 prompt_map 构成事件行");
        // 静态配置复位（同既有用例收尾口径）。
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendClaude);
        CHermesRunner::SetHermesRoot(QString());
        CHermesRunner::SetHermesNodePath(QString());
        CHermesRunner::SetHermesHomeOverride(QString());
#else
        QSKIP("非 Windows 平台跳过 stub e2e");
#endif
    }

    // ============ 2026.09.20 助手粘性后端（v2.4.193，取代 v2.4.183 清链语义） ============
    //   会话绑定后端后，全局切换不再清链：LoadAsstAdhoc 绑 "pi" → 全局切 hermes(stub)
    //   → SubmitAdhoc 仍走 pi runner（配置缺失失败，错误含 PIAgent；stub 日志零调用）；
    //   未绑定会话则绑当前全局。AsstAdhocBackend 随 LoadAsstAdhoc 记录。
    void testBackendSwitchStickyBinding() {
        QTemporaryDir oTmp;
        QVERIFY(oTmp.isValid());
        QDir().mkpath(oTmp.path() + QStringLiteral("/.autodev"));
        CProjectManager stPm(nullptr);
        QVERIFY(stPm.Open(oTmp.path()));
        CTaskOrchestrator stOrch(&stPm);

        // 绑定 "pi" + sid/撤销栈（模拟 pi 时代用过的助手）。
        QJsonArray aStack;
        {
            QJsonObject o1;
            o1[QStringLiteral("prompt")] = QStringLiteral("pi 时代的提问");
            o1[QStringLiteral("sid")] = QStringLiteral("pi-session-0001");
            aStack.append(o1);
        }
        stOrch.LoadAsstAdhoc(QStringLiteral("asst-a"),
                              QStringLiteral("pi-session-0001"),
                              aStack, QStringLiteral("hash-a"),
                              QStringLiteral("pi"));
        QCOMPARE(stOrch.AsstAdhocBackend(QStringLiteral("asst-a")), QStringLiteral("pi"));

        // 全局切到 hermes（stub 已配，pi 配置缺失）→ 提交仍走 pi。
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendHermes);
        int iFinished = 0;
        QStringList aEvents;
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocFinished,
                         [&](const QString&) { ++iFinished; });
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocEvent,
                         [&](const QString&, const QString& k, const QString& t) {
                             aEvents << k + QStringLiteral(":") + t;
                         });
        stOrch.SubmitAdhoc(QStringLiteral("asst-a"), QStringLiteral("hello"),
                           CTaskOrchestrator::PermAuto, QString(), nullptr);
        // pi runner 同步前置校验失败 → EmitFailed 直通（无需事件循环等待）。
        QVERIFY2(aEvents.join(QStringLiteral("|"))
                     .contains(QStringLiteral("PIAgent")),
                 qPrintable(QStringLiteral("粘性后端应由 pi runner 报配置错误，实际事件：%1")
                                .arg(aEvents.join(QStringLiteral("|")).left(200))));
        // 会话链未被清除（粘性：sid/撤销栈保留，等待回到 pi 环境后继续）。
        QCOMPARE(stOrch.AsstAdhocBackend(QStringLiteral("asst-a")), QStringLiteral("pi"));
        // 未绑定的新会话：绑当前全局（hermes）。
        QCOMPARE(stOrch.AsstAdhocBackend(QStringLiteral("asst-new")), QString());
        stOrch.LoadAsstAdhoc(QStringLiteral("asst-new"), QString(), QJsonArray(), QString());
        QCOMPARE(stOrch.AsstAdhocBackend(QStringLiteral("asst-new")), QString());

        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendClaude);
    }

    // ============ 2026.09.20 多条排队指令一次性合并投送 ============
    //   stub hermes CLI：读 stdin（prompt）→ 追加到日志文件 → 吐 session/assistant/
    //   result(success) NDJSON。hermes 后端 InjectUserTurn 恒 false，运行中发送的
    //   提示词全部进队列；轮 1 成功收尾时队列应整体合并为一次 SubmitAdhoc——
    //   断言：总共恰好 2 次进程调用（1 首轮 + 1 合并轮，旧版为 1+N 次）；第二次
    //   收到的 prompt 含全部【指令 N】定界；sigAdhocPendingStarted 每条各发一次。
    void queuedPromptsSingleSubmission() {
#ifdef Q_OS_WIN
        const QString sNode = QStandardPaths::findExecutable(QStringLiteral("node"));
        if (sNode.isEmpty()) {
            QSKIP("本机无 node，跳过 stub CLI 合并投送用例");
        }
        QTemporaryDir oTmp;
        QVERIFY(oTmp.isValid());
        const QString sProj = oTmp.path() + QStringLiteral("/proj");
        QDir().mkpath(sProj + QStringLiteral("/.autodev"));
        const QString sRoot = oTmp.path() + QStringLiteral("/HermesHarness");
        QVERIFY(QDir().mkpath(sRoot + QStringLiteral("/dist")));
        const QString sLog = oTmp.path() + QStringLiteral("/stub_calls.log");
        {
            QFile fCli(sRoot + QStringLiteral("/dist/cli.js"));
            QVERIFY(fCli.open(QIODevice::WriteOnly | QIODevice::Text));
            // stdin 收完先记日志，延时 1.5s 再吐成功事件（保证测试的排队窗口内轮确实
            //   在跑——不延时时 stub 秒回，qWait(400) 后轮已收尾，提示词走了新轮路径而不是入队）。
            fCli.write(QStringLiteral(
                "let s='';process.stdin.on('data',d=>s+=d);"
                "process.stdin.on('end',()=>{"
                "require('fs').appendFileSync(%1,'===\\n'+s+'\\n');"
                "setTimeout(()=>{"
                "console.log(JSON.stringify({type:'session',sessionId:'stub-sid-1'}));"
                "console.log(JSON.stringify({type:'assistant',text:'stub 完成',"
                "model:'stub-model',usage:{input:10,output:5}}));"
                "console.log(JSON.stringify({type:'result',subtype:'success',"
                "sessionId:'stub-sid-1',text:'stub 完成'}));"
                "},1500);"
                "});")
                .arg(QStringLiteral("'") + sLog + QStringLiteral("'"))
                .toUtf8());
            fCli.close();
        }
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendHermes);
        CHermesRunner::SetHermesRoot(sRoot);
        CHermesRunner::SetHermesNodePath(sNode);
        CHermesRunner::SetHermesModel(QStringLiteral("stub-model"));
        CHermesRunner::SetHermesApiKey(QStringLiteral("sk-stub"));
        CHermesRunner::SetHermesBaseUrl(QStringLiteral("http://stub:9000"));
        CHermesRunner::SetHermesHomeOverride(oTmp.path() + QStringLiteral("/home"));

        // 合并封装格式（纯函数）：逐条定界 + 顺序全部执行要求。
        const QString sMerged = CTaskOrchestrator::MergeQueuedPrompts(
            { QStringLiteral("第二条：修复登录页"), QStringLiteral("第三条：补充单元测试") });
        QVERIFY(sMerged.contains(QStringLiteral("2 条排队指令")));
        QVERIFY(sMerged.contains(QStringLiteral("【指令 1】\n第二条：修复登录页")));
        QVERIFY(sMerged.contains(QStringLiteral("【指令 2】\n第三条：补充单元测试")));

        CProjectManager stPm(nullptr);
        QVERIFY(stPm.Open(sProj));
        CTaskOrchestrator stOrch(&stPm);
        // 2026.09.26 锁定纯对话模式：本用例验证排队合并语义，深度链（规划/验证
        //   额外投递）会干扰投递次数断言；结束后复位 -1（按 config）。
        CTaskOrchestrator::SetAdhocDeepOverride(0);
        int iFinished = 0;
        QStringList aPendingStarted;
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocFinished,
                         [&](const QString&) { ++iFinished; });
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocPendingStarted,
                         [&](const QString&, const QString& s) { aPendingStarted << s; });

        // 首轮起跑后立刻排队两条（进程在跑 → InjectUserTurn=false → 入队）。
        stOrch.SubmitAdhoc(QStringLiteral("asst-q"), QStringLiteral("第一条：跑通构建"),
                           CTaskOrchestrator::PermAuto, QString(), nullptr);
        QTest::qWait(400);   // 令 stub 进程进入 Running（stdin 未关，轮未结束）
        stOrch.SubmitAdhoc(QStringLiteral("asst-q"), QStringLiteral("第二条：修复登录页"),
                           CTaskOrchestrator::PermAuto, QString(), nullptr);
        stOrch.SubmitAdhoc(QStringLiteral("asst-q"), QStringLiteral("第三条：补充单元测试"),
                           CTaskOrchestrator::PermAuto, QString(), nullptr);
        // 等全程收敛：2026-10-16 轮末改「先交还输入栏（finish#1）→ 延迟 1.5s 合并轮
        //   起跑 → 跑完 finish#2」，全程恰好两次 sigAdhocFinished（旧同步续发版为 1 次）。
        for (int iWait = 0; iWait < 600 && iFinished < 2; ++iWait) {
            QTest::qWait(100);
        }
        QCOMPARE(iFinished, 2);

        // 每条排队指令各转正一次。
        QCOMPARE(aPendingStarted.size(), 2);
        QVERIFY(aPendingStarted.contains(QStringLiteral("第二条：修复登录页")));
        QVERIFY(aPendingStarted.contains(QStringLiteral("第三条：补充单元测试")));

        // stub 恰好被调 2 次（旧版 = 1+N）；第二次收到的是合并后的单次投送。
        QFile fLog(sLog);
        QVERIFY(fLog.open(QIODevice::ReadOnly));
        const QString sCalls = QString::fromUtf8(fLog.readAll());
        fLog.close();
        QCOMPARE(sCalls.count(QStringLiteral("===")), 2);
        const int iSecond = sCalls.lastIndexOf(QStringLiteral("==="));
        const QString sSecondCall = sCalls.mid(iSecond);
        QVERIFY(sSecondCall.contains(QStringLiteral("【指令 1】")));
        QVERIFY(sSecondCall.contains(QStringLiteral("第二条：修复登录页")));
        QVERIFY(sSecondCall.contains(QStringLiteral("【指令 2】")));
        QVERIFY(sSecondCall.contains(QStringLiteral("第三条：补充单元测试")));
        // 注：第二次调用中可能出现首轮文本（跨轮上下文回灌的历史记录，非独立投送）；
        // 「一次性」由恰 2 次调用 + 全部【指令 N】同投一次共同判定。

        // 静态配置复位（不泄漏给同进程后续用例）。
        CTaskOrchestrator::SetAdhocDeepOverride(-1);
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendClaude);
        CHermesRunner::SetHermesRoot(QString());
        CHermesRunner::SetHermesNodePath(QString());
        CHermesRunner::SetHermesHomeOverride(QString());
#else
        QSKIP("非 Windows 平台跳过");
#endif // Q_OS_WIN
    }

    // ============ 2026.09.20 排队指令删除/编辑（编排器侧端到端） ============
    //   stub hermes CLI 运行中入队两条 → RemoveQueuedAdhoc 删一条 + EditQueuedAdhoc
    //   改一条 → 轮 1 结束后续发的就是「删除已生效 + 改写后文本」（单条直投）。
    void queuedPromptsRemoveEdit() {
#ifdef Q_OS_WIN
        const QString sNode = QStandardPaths::findExecutable(QStringLiteral("node"));
        if (sNode.isEmpty()) {
            QSKIP("本机无 node，跳过 stub CLI 删除/编辑用例");
        }
        QTemporaryDir oTmp;
        QVERIFY(oTmp.isValid());
        const QString sProj = oTmp.path() + QStringLiteral("/proj");
        QDir().mkpath(sProj + QStringLiteral("/.autodev"));
        const QString sRoot = oTmp.path() + QStringLiteral("/HermesHarness");
        QVERIFY(QDir().mkpath(sRoot + QStringLiteral("/dist")));
        const QString sLog = oTmp.path() + QStringLiteral("/stub_calls.log");
        {
            QFile fCli(sRoot + QStringLiteral("/dist/cli.js"));
            QVERIFY(fCli.open(QIODevice::WriteOnly | QIODevice::Text));
            fCli.write(QStringLiteral(
                "let s='';process.stdin.on('data',d=>s+=d);"
                "process.stdin.on('end',()=>{"
                "require('fs').appendFileSync(%1,'===\\n'+s+'\\n');"
                "setTimeout(()=>{"
                "console.log(JSON.stringify({type:'session',sessionId:'stub-sid-1'}));"
                "console.log(JSON.stringify({type:'assistant',text:'stub 完成',"
                "model:'stub-model',usage:{input:10,output:5}}));"
                "console.log(JSON.stringify({type:'result',subtype:'success',"
                "sessionId:'stub-sid-1',text:'stub 完成'}));"
                "},1500);"
                "});")
                .arg(QStringLiteral("'") + sLog + QStringLiteral("'"))
                .toUtf8());
            fCli.close();
        }
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendHermes);
        CHermesRunner::SetHermesRoot(sRoot);
        CHermesRunner::SetHermesNodePath(sNode);
        CHermesRunner::SetHermesModel(QStringLiteral("stub-model"));
        CHermesRunner::SetHermesApiKey(QStringLiteral("sk-stub"));
        CHermesRunner::SetHermesBaseUrl(QStringLiteral("http://stub:9000"));
        CHermesRunner::SetHermesHomeOverride(oTmp.path() + QStringLiteral("/home"));

        CProjectManager stPm(nullptr);
        QVERIFY(stPm.Open(sProj));
        CTaskOrchestrator stOrch(&stPm);
        // 2026.09.26 同 queuedPromptsSingleSubmission：锁定纯对话模式验证队列编辑语义。
        CTaskOrchestrator::SetAdhocDeepOverride(0);
        int iFinished = 0;
        QStringList aPendingStarted;
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocFinished,
                         [&](const QString&) { ++iFinished; });
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocPendingStarted,
                         [&](const QString&, const QString& s) { aPendingStarted << s; });

        const QString sQ2 = QStringLiteral("第二批：重构配置模块");
        const QString sQ3 = QStringLiteral("第三批：更新文档");
        const QString sQ3New = QStringLiteral("第三批（改）：更新文档并补充示例");
        stOrch.SubmitAdhoc(QStringLiteral("asst-re"), QStringLiteral("第一批：跑通构建"),
                           CTaskOrchestrator::PermAuto, QString(), nullptr);
        QTest::qWait(400);   // 首轮进程进入 Running（stub 延时 1.5s 才回包）
        stOrch.SubmitAdhoc(QStringLiteral("asst-re"), sQ2,
                           CTaskOrchestrator::PermAuto, QString(), nullptr);
        stOrch.SubmitAdhoc(QStringLiteral("asst-re"), sQ3,
                           CTaskOrchestrator::PermAuto, QString(), nullptr);
        // 队列内删除/改写（未发送）；未命中与空白改写拒绝。
        QVERIFY(stOrch.RemoveQueuedAdhoc(QStringLiteral("asst-re"), sQ2));
        QVERIFY(stOrch.EditQueuedAdhoc(QStringLiteral("asst-re"), sQ3, sQ3New));
        QVERIFY(!stOrch.RemoveQueuedAdhoc(QStringLiteral("asst-re"),
                                          QStringLiteral("不存在的指令")));
        QVERIFY(!stOrch.EditQueuedAdhoc(QStringLiteral("asst-re"), sQ3New,
                                        QStringLiteral("  ")));

        // 2026-10-16 轮末延迟 1.5s 续发：等 finish#1（轮 1 交还输入栏）+ finish#2（续发轮）。
        for (int iWait = 0; iWait < 600 && iFinished < 2; ++iWait) {
            QTest::qWait(100);
        }
        QCOMPARE(iFinished, 2);

        // 续发只转正了改写后的那一条。
        QCOMPARE(aPendingStarted.size(), 1);
        QCOMPARE(aPendingStarted.at(0), sQ3New);

        // stub 恰 2 次调用；第二次（续发）含改写后文本、不含被删与改前文本。
        QFile fLog(sLog);
        QVERIFY(fLog.open(QIODevice::ReadOnly));
        const QString sCalls = QString::fromUtf8(fLog.readAll());
        fLog.close();
        QCOMPARE(sCalls.count(QStringLiteral("===")), 2);
        const int iSecond = sCalls.lastIndexOf(QStringLiteral("==="));
        const QString sSecondCall = sCalls.mid(iSecond);
        QVERIFY(sSecondCall.contains(sQ3New));
        QVERIFY(!sSecondCall.contains(sQ3));
        QVERIFY(!sSecondCall.contains(sQ2));

        CTaskOrchestrator::SetAdhocDeepOverride(-1);
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendClaude);
        CHermesRunner::SetHermesRoot(QString());
        CHermesRunner::SetHermesNodePath(QString());
        CHermesRunner::SetHermesHomeOverride(QString());
#else
        QSKIP("非 Windows 平台跳过");
#endif // Q_OS_WIN
    }

    // ============ 2026.09.26 专家助手深度模式端到端（stub hermes 三轮闭环） ============
//   桩 CLI 按提示词特征分流：规划轮→含验收标准的计划；执行轮→改码（带 tool 事件
//   触发 bTurnSawTool）；验证轮→VERIFY:PASS。断言事件链 deep_plan→deep_plan_done→
//   deep_verify→deep_verify_pass→done、恰 3 次进程投递、无回炉/重启/跳验。
    void deepModeHappyPath() {
#ifdef Q_OS_WIN
        const QString sNode = QStandardPaths::findExecutable(QStringLiteral("node"));
        if (sNode.isEmpty()) {
            QSKIP("本机无 node，跳过深度链 stub 用例");
        }
        QTemporaryDir oTmp;
        QVERIFY(oTmp.isValid());
        const QString sProj = oTmp.path() + QStringLiteral("/proj");
        QDir().mkpath(sProj + QStringLiteral("/.autodev"));
        const QString sRoot = oTmp.path() + QStringLiteral("/HermesHarness");
        QVERIFY(QDir().mkpath(sRoot + QStringLiteral("/dist")));
        const QString sLog = oTmp.path() + QStringLiteral("/stub_calls.log");
        {
            QFile fCli(sRoot + QStringLiteral("/dist/cli.js"));
            QVERIFY(fCli.open(QIODevice::WriteOnly | QIODevice::Text));
            fCli.write(QStringLiteral(
                "process.on('uncaughtException',e=>{"
                "require('fs').writeFileSync('%1',''+e.stack);process.exit(99);});"
                "let s='';process.stdin.on('data',d=>s+=d);"
                "process.stdin.on('end',()=>{"
                "require('fs').appendFileSync(%2,'===\\n'+s+'\\n');"
                "const sid='stub-'+require('crypto').randomBytes(3).toString('hex');"
                "let text='已完成';let withTool=false;"
                "if(s.includes('专家模式·验证轮')){text='核验证据：编译通过、用例全绿\\nVERIFY:PASS';}"
                "else if(s.includes('专家模式·规划轮')){text='## 目标\\n演示目标\\n"
                "## 实施步骤\\n1. 改 a.cpp\\n## 验收标准\\n1. 编译零错误\\n2. 行为符合预期';}"
                "else{withTool=true;}"
                "setTimeout(()=>{"
                "if(withTool){console.log(JSON.stringify({type:'tool',tool:'Edit',"
                "input:{file:'a.cpp'}}));}"
                "console.log(JSON.stringify({type:'session',sessionId:sid}));"
                "console.log(JSON.stringify({type:'assistant',text:text,"
                "model:'stub-model',usage:{input:10,output:5}}));"
                "console.log(JSON.stringify({type:'result',subtype:'success',"
                "sessionId:sid,text:text}));"
                "},300);"
                "});")
                .arg(oTmp.path() + QStringLiteral("/stub_err.log"),
                     QStringLiteral("'") + sLog + QStringLiteral("'"))
                .toUtf8());
            fCli.close();
        }
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendHermes);
        CHermesRunner::SetHermesRoot(sRoot);
        CHermesRunner::SetHermesNodePath(sNode);
        CHermesRunner::SetHermesModel(QStringLiteral("stub-model"));
        CHermesRunner::SetHermesApiKey(QStringLiteral("sk-stub"));
        CHermesRunner::SetHermesBaseUrl(QStringLiteral("http://stub:9000"));
        CHermesRunner::SetHermesHomeOverride(oTmp.path() + QStringLiteral("/home"));

        CProjectManager stPm(nullptr);
        QVERIFY(stPm.Open(sProj));
        CTaskOrchestrator stOrch(&stPm);
        CTaskOrchestrator::SetAdhocDeepOverride(1);   // 强制深度链（不依赖机器 config）
        int iFinished = 0;
        QStringList aKinds;
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocFinished,
                         [&](const QString&) { ++iFinished; });
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocEvent,
                         [&](const QString&, const QString& k, const QString&) {
                             aKinds << k;
                         });
        stOrch.SubmitAdhoc(QStringLiteral("asst-deep"), QStringLiteral("给 a.cpp 加个入口函数"),
                           CTaskOrchestrator::PermAuto, QString(), nullptr);
        for (int iWait = 0; iWait < 300 && iFinished < 1; ++iWait) {
            QTest::qWait(100);
        }
        QCOMPARE(iFinished, 1);
        // 事件链：规划→规划完成→验证→验证通过→done；不得出现回炉/重启/失败/跳验。
        QVERIFY(aKinds.contains(QStringLiteral("deep_plan")));
        QVERIFY(aKinds.contains(QStringLiteral("deep_plan_done")));
        QVERIFY(aKinds.contains(QStringLiteral("deep_verify")));
        QVERIFY(aKinds.contains(QStringLiteral("deep_verify_pass")));
        QVERIFY(aKinds.contains(QStringLiteral("done")));
        QVERIFY(!aKinds.contains(QStringLiteral("deep_retry")));
        QVERIFY(!aKinds.contains(QStringLiteral("deep_restart")));
        QVERIFY(!aKinds.contains(QStringLiteral("deep_fail")));
        QVERIFY(!aKinds.contains(QStringLiteral("deep_skip_verify")));
        QVERIFY(!aKinds.contains(QStringLiteral("stage_failed")));
        // 首事件：deep_plan（工作量评估上调轮次预算时其前会多一条 turns_budget）。
        QVERIFY(aKinds.first() == QStringLiteral("deep_plan")
                || (aKinds.first() == QStringLiteral("turns_budget")
                    && aKinds.value(1) == QStringLiteral("deep_plan")));
        QCOMPARE(aKinds.last(), QStringLiteral("done"));
        // 恰 3 次进程投递：规划 + 执行 + 验证。
        QFile fLog(sLog);
        QVERIFY(fLog.open(QIODevice::ReadOnly));
        const QString sCalls = QString::fromUtf8(fLog.readAll());
        fLog.close();
        QCOMPARE(sCalls.count(QStringLiteral("===")), 3);
        // 规划产物已传递给执行轮：第二次投递的提示词含「验收标准」。
        const int iFirst = sCalls.indexOf(QStringLiteral("==="));
        const int iSecondCall = sCalls.indexOf(QStringLiteral("==="), iFirst + 3);
        const int iThird = sCalls.indexOf(QStringLiteral("==="), iSecondCall + 3);
        QVERIFY(iThird > iSecondCall);
        QVERIFY(sCalls.mid(iSecondCall, iThird - iSecondCall)
                    .contains(QStringLiteral("验收标准")));

        CTaskOrchestrator::SetAdhocDeepOverride(-1);
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendClaude);
        CHermesRunner::SetHermesRoot(QString());
        CHermesRunner::SetHermesNodePath(QString());
        CHermesRunner::SetHermesHomeOverride(QString());
#else
        QSKIP("非 Windows 平台跳过");
#endif // Q_OS_WIN
    }

    // ============ AC2.1 / AC2.4：Verify 阶段定义 ============

    // Verify 阶段存在于定义表，枚举值=14（不动 1~13）。
    void testVerifyStageEnumAndDef() {
        QCOMPARE(int(EStage::Verify), 14);
        const SStageDef* pDef = FindStage(EStage::Verify);
        QVERIFY2(pDef != nullptr, "Verify stage missing from GetStageDefs()");
        QCOMPARE(pDef->sId, QStringLiteral("verify"));
        QCOMPARE(pDef->sNameZh, QStringLiteral("验证"));
        QCOMPARE(pDef->sPromptFile, QStringLiteral("14_verify.md"));
        QCOMPARE(pDef->sOutput, QStringLiteral("verify.md"));
        QVERIFY(!pDef->sOutput.isEmpty());
    }

    // FindStageById("verify") 可命中。
    void testFindStageByIdVerify() {
        const SStageDef* pDef = FindStageById(QStringLiteral("verify"));
        QVERIFY(pDef != nullptr);
        QCOMPARE(pDef->eStage, EStage::Verify);
    }

    // 既有 1~13 阶段编号与 id 全部保持（NFR1：不破坏既有阶段）。
    void testLegacyStagesUnchanged() {
        QCOMPARE(int(EStage::Intake), 1);
        QCOMPARE(int(EStage::ConfirmReq), 2);
        QCOMPARE(int(EStage::ReviewReq), 3);
        QCOMPARE(int(EStage::Design), 4);
        QCOMPARE(int(EStage::ReviewDesign), 5);
        QCOMPARE(int(EStage::Plan), 6);
        QCOMPARE(int(EStage::ReviewPlan), 7);
        QCOMPARE(int(EStage::Develop), 8);
        QCOMPARE(int(EStage::CodeReview), 9);
        QCOMPARE(int(EStage::Test), 10);
        QCOMPARE(int(EStage::RootCause), 11);
        QCOMPARE(int(EStage::RootCauseVerify), 12);
        QCOMPARE(int(EStage::BugFix), 13);
        // 定义表至少 14 行。
        QVERIFY(GetStageDefs().size() >= 14);
    }

    // AC2.4：Verify 工具集 deny 名单不低于 Develop（Develop deny=""，Verify 也应为空，不禁基础工具）。
    void testVerifyToolsNotBelowDev() {
        const QString sDev    = ToolsDev();
        const QString sVerify = ToolsVerify();
        // Develop 禁用工具集为空串；Verify 必须 <= Develop 权限收紧度，即 Verify 也禁用更少或同等。
        // 这里语义：Verify 的 deny 列表不应比 Develop 多禁任何基础工具（Edit/Bash 等）。
        QVERIFY2(!sVerify.contains(QLatin1String("Edit")),
                 "Verify must allow Edit (insert/cleanup debug code)");
        QVERIFY2(!sVerify.contains(QLatin1String("Bash")),
                 "Verify must allow Bash (compile/run)");
        Q_UNUSED(sDev);
    }

    // ============ AC2.2 / AC-N1：Verify 编入流程 ============

    // Feature 流：Verify 在 CodeReview 后、Test 前。
    void testVerifyInFeatureFlow() {
        const QList<EStage> aFlow = CStageMachine::GetFlowStages(ETaskType::Feature);
        const int iCR = aFlow.indexOf(EStage::CodeReview);
        const int iV  = aFlow.indexOf(EStage::Verify);
        const int iT  = aFlow.indexOf(EStage::Test);
        QVERIFY2(iV >= 0, "Verify not in Feature flow");
        QVERIFY2(iCR >= 0 && iT >= 0, "CodeReview/Test missing");
        QVERIFY2(iCR < iV && iV < iT, "Verify must sit between CodeReview and Test");
        QCOMPARE(CStageMachine::NextStage(ETaskType::Feature, EStage::CodeReview).value_or(EStage::Intake),
                 EStage::Verify);
        QCOMPARE(CStageMachine::NextStage(ETaskType::Feature, EStage::Verify).value_or(EStage::Intake),
                 EStage::Test);
        QVERIFY(CStageMachine::StageInFlow(ETaskType::Feature, EStage::Verify));
    }

    // Bugfix 流：Verify 在 CodeReview 后、Test 前（同上）。
    void testVerifyInBugfixFlow() {
        const QList<EStage> aFlow = CStageMachine::GetFlowStages(ETaskType::Bugfix);
        const int iCR = aFlow.indexOf(EStage::CodeReview);
        const int iV  = aFlow.indexOf(EStage::Verify);
        const int iT  = aFlow.indexOf(EStage::Test);
        QVERIFY2(iV >= 0, "Verify not in Bugfix flow");
        QVERIFY2(iCR >= 0 && iT >= 0, "CodeReview/Test missing");
        QVERIFY2(iCR < iV && iV < iT, "Verify must sit between CodeReview and Test");
        QCOMPARE(CStageMachine::NextStage(ETaskType::Bugfix, EStage::CodeReview).value_or(EStage::Intake),
                 EStage::Verify);
        QCOMPARE(CStageMachine::NextStage(ETaskType::Bugfix, EStage::Verify).value_or(EStage::Intake),
                 EStage::Test);
    }

    // AC-N1：Verify 不在 RejectTarget 路由表内 → 走 default 返回自身（不被当成评审驳回源）。
    // 2026-11-02 RejectTarget 增任务类型参数（bugfix 流 CodeReview/Test 回 BugFix）。
    void testVerifyNotInRejectTarget() {
        QCOMPARE(CStageMachine::RejectTarget(EStage::Verify, ETaskType::Feature), EStage::Verify);
        // 既有驳回路由不变（feature 流）。
        QCOMPARE(CStageMachine::RejectTarget(EStage::CodeReview, ETaskType::Feature), EStage::Develop);
        QCOMPARE(CStageMachine::RejectTarget(EStage::ReviewReq, ETaskType::Feature), EStage::ConfirmReq);
        QCOMPARE(CStageMachine::RejectTarget(EStage::Test, ETaskType::Feature), EStage::Develop);
        // 新增：bugfix 流 CodeReview/Test 回 BugFix（原硬编码 Develop 得流外阶段）。
        QCOMPARE(CStageMachine::RejectTarget(EStage::CodeReview, ETaskType::Bugfix), EStage::BugFix);
        QCOMPARE(CStageMachine::RejectTarget(EStage::Test, ETaskType::Bugfix), EStage::BugFix);
    }

    // Feature 流首阶段仍为 Intake（既有行为不变）。
    void testFirstStageUnchanged() {
        QCOMPARE(CStageMachine::FirstStage(ETaskType::Feature), EStage::Intake);
        QCOMPARE(CStageMachine::FirstStage(ETaskType::Bugfix), EStage::Intake);
    }

    // ============ AC1.2：指纹 Diff 三类变化 ============

    // 构造 prev/cur 纯内存指纹列表，Diff 应分别命中 新增/修改/删除。
    void testDiffThreeClasses() {
        QList<SFileFingerprint> aPrev;
        aPrev << MkFp(QStringLiteral("src/a.cpp"), 100, 1000000)
              << MkFp(QStringLiteral("src/b.cpp"), 200, 2000000)
              << MkFp(QStringLiteral("src/c.cpp"), 300, 3000000);

        QList<SFileFingerprint> aCur;
        aCur << MkFp(QStringLiteral("src/a.cpp"), 100, 1000000)   // 不变
             << MkFp(QStringLiteral("src/b.cpp"), 999, 2000000)   // size 变 → 修改
             << MkFp(QStringLiteral("src/d.cpp"), 400, 4000000);  // 新增（c 被删）

        const SGuideChangeSet stCh = CGuideFingerprintScanner::Diff(aPrev, aCur);
        QCOMPARE(stCh.aAdded.size(), 1);
        QCOMPARE(stCh.aAdded.first().sRelPath, QStringLiteral("src/d.cpp"));
        QCOMPARE(stCh.aModified.size(), 1);
        QCOMPARE(stCh.aModified.first().sRelPath, QStringLiteral("src/b.cpp"));
        QCOMPARE(stCh.aDeleted.size(), 1);
        QCOMPARE(stCh.aDeleted.first(), QStringLiteral("src/c.cpp"));
    }

    // mtime 变（size 不变）也应判为修改。
    void testDiffMtimeChangeIsModified() {
        QList<SFileFingerprint> aPrev;
        aPrev << MkFp(QStringLiteral("x.h"), 50, 1111111);
        QList<SFileFingerprint> aCur;
        aCur << MkFp(QStringLiteral("x.h"), 50, 9999999);
        const SGuideChangeSet stCh = CGuideFingerprintScanner::Diff(aPrev, aCur);
        QCOMPARE(stCh.aModified.size(), 1);
        QVERIFY(stCh.aAdded.isEmpty());
        QVERIFY(stCh.aDeleted.isEmpty());
    }

    // 完全一致 → 三类全空。
    void testDiffNoChange() {
        QList<SFileFingerprint> aPrev;
        aPrev << MkFp(QStringLiteral("a"), 1, 1) << MkFp(QStringLiteral("b"), 2, 2);
        QList<SFileFingerprint> aCur;
        aCur << MkFp(QStringLiteral("a"), 1, 1) << MkFp(QStringLiteral("b"), 2, 2);
        const SGuideChangeSet stCh = CGuideFingerprintScanner::Diff(aPrev, aCur);
        QVERIFY(stCh.aAdded.isEmpty());
        QVERIFY(stCh.aModified.isEmpty());
        QVERIFY(stCh.aDeleted.isEmpty());
    }

    // ============ AC1.2：端到端 Scan → Parse → Diff（真文件系统）============

    void testScanParseDiffEndToEnd() {
        const QString sRoot = MakeSandbox();
        WriteFile(sRoot, QStringLiteral("main.cpp"), "int main(){return 0;}");
        WriteFile(sRoot, QStringLiteral("lib/util.h"), "#pragma once\n");

        // 用扫描结果回填 guide 指纹表（模拟上次记录的状态）。
        QList<SFileFingerprint> aPrev = CGuideFingerprintScanner::ScanProject(sRoot);
        QCOMPARE(aPrev.size(), 2);
        WriteGuideWithFp(sRoot, aPrev);

        // 制造变化：新增 add.cpp、修改 main.cpp、删除 util.h。
        QFile::remove(sRoot + QStringLiteral("/lib/util.h"));
        WriteFile(sRoot, QStringLiteral("main.cpp"), "int main(){return 1;} // changed");
        WriteFile(sRoot, QStringLiteral("add.cpp"), "int extra;");

        QList<SFileFingerprint> aCur = CGuideFingerprintScanner::ScanProject(sRoot);
        QList<SFileFingerprint> aPrevParsed = CGuideFingerprintScanner::ParseFingerprintTable(
            [&]() { QFile f(sRoot + QStringLiteral("/.autodev/guide.md")); f.open(QIODevice::ReadOnly); QString s = QTextStream(&f).readAll(); return s; }());
        const SGuideChangeSet stCh = CGuideFingerprintScanner::Diff(aPrevParsed, aCur);

        QVERIFY2(stCh.aAdded.size() >= 1, "add.cpp should be detected as added");
        QVERIFY2(!stCh.aDeleted.isEmpty(), "util.h should be detected as deleted");
        QVERIFY2(stCh.aDeleted.contains(QStringLiteral("lib/util.h")), "util.h missing from deleted");
        QVERIFY2(!stCh.aModified.isEmpty(), "main.cpp should be detected as modified");
        Wipe(sRoot);
    }

    // ============ AC1.5（2026.08.26 修订）：只排隐藏目录（含 .git/.vs）+ .autodev ============

    void testScanExcludesBuildDirs() {
        const QString sRoot = MakeSandbox();
        WriteFile(sRoot, QStringLiteral("real.cpp"), "x");
        // 隐藏目录（.git/.vs/任意 '.' 开头）与 .autodev 不应计入。
        WriteFile(sRoot, QStringLiteral("build/obj.o"), "build artifact");
        WriteFile(sRoot, QStringLiteral("Execute/foo.exe"), "exe");
        WriteFile(sRoot, QStringLiteral(".autodev/guide.md"), "g");
        WriteFile(sRoot, QStringLiteral("doc/readme.txt"), "doc");
        WriteFile(sRoot, QStringLiteral(".git/config"), "git");
        WriteFile(sRoot, QStringLiteral(".vs/sln.docstate"), "vs");
        WriteFile(sRoot, QStringLiteral(".hidden/deep/x.cpp"), "hidden dir");
        WriteFile(sRoot, QStringLiteral("sub/.hiddendir/y.cpp"), "nested hidden dir");

        const QList<SFileFingerprint> aFp = CGuideFingerprintScanner::ScanProject(sRoot);
        QStringList aPaths;
        for (const SFileFingerprint& r : aFp) {
            aPaths << r.sRelPath;
        }
        QVERIFY2(aPaths.contains(QStringLiteral("real.cpp")), "real.cpp must be scanned");
        // 2026.08.26 新语义：build/Execute/doc 不再缺省排除（用户需求：除隐藏外都不排除）。
        QVERIFY2(aPaths.contains(QStringLiteral("build/obj.o")), "build/ must be scanned (new default)");
        QVERIFY2(aPaths.contains(QStringLiteral("Execute/foo.exe")), "Execute/ must be scanned (new default)");
        QVERIFY2(aPaths.contains(QStringLiteral("doc/readme.txt")), "doc/ must be scanned (new default)");
        // 2026.08.26 二次修正：.autodev 也不排除（用户明确要求），扫描层照常入表。
        QVERIFY2(aPaths.contains(QStringLiteral(".autodev/guide.md")),
                 ".autodev/ must be scanned (user request); only guide.md is filtered at Diff level");
        for (const QString& s : aPaths) {
            QVERIFY2(!s.startsWith(QStringLiteral(".git/")),
                     qPrintable(QStringLiteral(".git/ must be excluded, got: ") + s));
            QVERIFY2(!s.startsWith(QStringLiteral(".vs/")),
                     qPrintable(QStringLiteral(".vs/ must be excluded, got: ") + s));
            QVERIFY2(!s.startsWith(QStringLiteral(".hidden/")),
                     qPrintable(QStringLiteral(".hidden/ must be excluded, got: ") + s));
            QVERIFY2(!s.contains(QStringLiteral("/.hiddendir/")),
                     qPrintable(QStringLiteral("nested hidden dir must be excluded, got: ") + s));
        }
        Wipe(sRoot);
    }

    // 2026.08.26：.autodev 入扫描，但指纹表自身 guide.md 不参与 Diff（防回写自我变更死循环）。
    void testDiffIgnoresGuideSelf() {
        QList<SFileFingerprint> aPrev;
        aPrev << MkFp(QStringLiteral("src/a.cpp"), 100, 1000000)
              << MkFp(QStringLiteral(".autodev/guide.md"), 500, 1000000)
              << MkFp(QStringLiteral(".autodev/record.md"), 50, 1000000);
        QList<SFileFingerprint> aCur;
        aCur << MkFp(QStringLiteral("src/a.cpp"), 100, 1000000)          // 不变
             << MkFp(QStringLiteral(".autodev/guide.md"), 999, 9999999)  // 自身变化 → 应被过滤
             << MkFp(QStringLiteral(".autodev/record.md"), 80, 2000000); // 正常跟踪 → 修改
        const SGuideChangeSet stCh = CGuideFingerprintScanner::Diff(aPrev, aCur);
        QVERIFY(stCh.aAdded.isEmpty());
        QVERIFY(stCh.aDeleted.isEmpty());
        QCOMPARE(stCh.aModified.size(), 1);
        QCOMPARE(stCh.aModified.first().sRelPath, QStringLiteral(".autodev/record.md"));
    }

    // AC1.5 细节：同前缀名不应误伤（buildfoo 不等于 build）。
    void testScanExcludesDoNotOvermatch() {
        const QString sRoot = MakeSandbox();
        WriteFile(sRoot, QStringLiteral("buildutil/x.cpp"), "x");   // build+util，非 build/
        WriteFile(sRoot, QStringLiteral("buildfoo/y.cpp"), "y");    // build+foo
        const QList<SFileFingerprint> aFp = CGuideFingerprintScanner::ScanProject(sRoot);
        QStringList aPaths;
        for (const SFileFingerprint& r : aFp) {
            aPaths << r.sRelPath;
        }
        QVERIFY2(aPaths.contains(QStringLiteral("buildutil/x.cpp")),
                 "buildutil/ must NOT be mistaken for build/");
        QVERIFY2(aPaths.contains(QStringLiteral("buildfoo/y.cpp")),
                 "buildfoo/ must NOT be mistaken for build/");
        Wipe(sRoot);
    }

    // ============ AC1.4：无变化 → WriteIncremental 不改指纹表（逐字节保留）============

    void testWriteIncrementalNoChangePreservesTable() {
        const QString sRoot = MakeSandbox();
        WriteFile(sRoot, QStringLiteral("a.cpp"), "aaaa");
        WriteFile(sRoot, QStringLiteral("b.cpp"), "bbbb");

        QList<SFileFingerprint> aFp = CGuideFingerprintScanner::ScanProject(sRoot);
        const QString sGuideBefore = WriteGuideWithFp(sRoot, aFp);

        // 重新扫描（无任何文件变化）→ Diff 全空 → WriteIncremental 应保持指纹表字节不变。
        QList<SFileFingerprint> aCur = CGuideFingerprintScanner::ScanProject(sRoot);
        SGuideChangeSet stEmpty;   // 三类全空
        const QString sGuidePath = sRoot + QStringLiteral("/.autodev/guide.md");
        const bool bOk = CGuideFingerprintScanner::WriteIncremental(sGuidePath, aCur, stEmpty,
                                                                    QStringLiteral("2026-08-13T00:00:00"));
        QVERIFY2(bOk, "WriteIncremental should succeed on a valid guide with table");

        QFile f2(sGuidePath);
        f2.open(QIODevice::ReadOnly | QIODevice::Text);
        const QString sGuideAfter = QTextStream(&f2).readAll();

        // 指纹表段（BEGIN..END）必须与写前逐字节一致。
        auto ExtractTable = [](const QString& a_s) {
            const int iB = a_s.indexOf(CGuideFingerprintScanner::s_sBeginMarker);
            const int iE = a_s.indexOf(CGuideFingerprintScanner::s_sEndMarker);
            if (iB < 0 || iE <= iB) {
                return QString();
            }
            return a_s.mid(iB, (iE + CGuideFingerprintScanner::s_sEndMarker.length()) - iB);
        };
        QCOMPARE(ExtractTable(sGuideBefore), ExtractTable(sGuideAfter));
        Wipe(sRoot);
    }

    // ============ 2026-10-22 变更日志段保留上限（防无界增长）============
    // 40 条旧日志 + 追加 1 条 → 只保留最近 30 条（含新追加的）；正文与指纹表不受影响。
    void testWriteIncrementalChangeLogPrune() {
        const QString sRoot = MakeSandbox();
        WriteFile(sRoot, QStringLiteral("a.cpp"), "aaaa");
        QList<SFileFingerprint> aFp = CGuideFingerprintScanner::ScanProject(sRoot);
        const QString sGuidePath = sRoot + QStringLiteral("/.autodev/guide.md");
        QString sGuide = WriteGuideWithFp(sRoot, aFp);
        // 追加 40 条历史变更日志。
        sGuide += QStringLiteral("\n## 变更日志（增量）\n");
        for (int i = 1; i <= 40; ++i) {
            sGuide += QStringLiteral("- [2026-10-%1T00:00:00] 修改：f%1.cpp\n")
                          .arg(i, 2, 10, QLatin1Char('0'));
        }
        {
            QFile f(sGuidePath);
            f.open(QIODevice::WriteOnly | QIODevice::Truncate);
            f.write(sGuide.toUtf8());
            f.close();
        }
        // 触发一次有变化的追加（新增 z.cpp）。
        SGuideChangeSet stCh;
        stCh.aAdded << MkFp(QStringLiteral("z.cpp"), 10, 10);
        QVERIFY(CGuideFingerprintScanner::WriteIncremental(
                    sGuidePath, aFp, stCh, QStringLiteral("2026-10-22T12:00:00")));
        QFile f2(sGuidePath);
        f2.open(QIODevice::ReadOnly | QIODevice::Text);
        const QString sAfter = QTextStream(&f2).readAll();
        const int iLog = sAfter.indexOf(CGuideFingerprintScanner::s_sChangeLogHeader);
        QVERIFY(iLog >= 0);
        const QStringList aEntries = sAfter.mid(
            iLog + CGuideFingerprintScanner::s_sChangeLogHeader.length())
            .split(QLatin1Char('\n'), Qt::SkipEmptyParts)
            .filter(QStringLiteral("-"));
        QCOMPARE(aEntries.size(), 30);                       // 只剩 30 条
        QCOMPARE(aEntries.last(), QStringLiteral("- [2026-10-22T12:00:00] 新增：z.cpp"));
        QVERIFY(!aEntries.contains(QStringLiteral("- [2026-10-11T00:00:00] 修改：f11.cpp")));  // 第 11 条已裁
        QVERIFY(aEntries.contains(QStringLiteral("- [2026-10-12T00:00:00] 修改：f12.cpp")));   // 第 12 条恰保留
        QVERIFY(sAfter.contains(QStringLiteral("一些描述文字")));   // 正文不受影响
        Wipe(sRoot);
    }

    // ============ 健壮性：异常输入安全返回 ============

    // guide 不存在 → WriteIncremental 返回 false（调用方走全量）。
    void testWriteIncrementalMissingFile() {
        SGuideChangeSet stCh;
        stCh.aAdded << MkFp(QStringLiteral("z.cpp"), 1, 1);
        const bool bOk = CGuideFingerprintScanner::WriteIncremental(
            QDir::tempPath() + QStringLiteral("/ac_verify_nonexistent_") +
                QString::number(reinterpret_cast<quintptr>(this)) + QStringLiteral("/guide.md"),
            {}, stCh, QStringLiteral("ts"));
        QVERIFY2(!bOk, "WriteIncremental on missing guide must return false");
    }

    // guide 存在但无 BEGIN..END 段 → 返回 false。
    void testWriteIncrementalNoTableReturnsFalse() {
        const QString sRoot = MakeSandbox();
        const QString sGuidePath = sRoot + QStringLiteral("/.autodev/guide.md");
        QFile f(sGuidePath);
        f.open(QIODevice::WriteOnly | QIODevice::Truncate);
        f.write("# 工程指引\n\n没有指纹表的 guide。\n");
        f.close();

        SGuideChangeSet stCh;
        stCh.aAdded << MkFp(QStringLiteral("z.cpp"), 1, 1);
        const bool bOk = CGuideFingerprintScanner::WriteIncremental(sGuidePath, {}, stCh, QStringLiteral("ts"));
        QVERIFY2(!bOk, "WriteIncremental on guide without table must return false");
        Wipe(sRoot);
    }

    // ParseFingerprintTable：空串 / 无标记 → 空表（不抛）。
    void testParseEmptyAndMissing() {
        QVERIFY(CGuideFingerprintScanner::ParseFingerprintTable(QString()).isEmpty());
        QVERIFY(CGuideFingerprintScanner::ParseFingerprintTable(
            QStringLiteral("no markers here")).isEmpty());
    }

    // ScanProject：目录不存在 → 空表（不抛）。
    void testScanMissingDirEmpty() {
        const QList<SFileFingerprint> aFp = CGuideFingerprintScanner::ScanProject(
            QDir::tempPath() + QStringLiteral("/ac_verify_definitely_missing_") +
            QString::number(reinterpret_cast<quintptr>(this)));
        QVERIFY(aFp.isEmpty());
    }
    // ============ 2026.08.15 流程档位：ResolveFlow / FilterInputs / 流重载 NextStage ============

    // 空 custom → 完整规范流（旧任务兼容，序一致）。
    void testResolveFlowEmptyIsCanonical() {
        const QList<EStage> aResolved = ResolveFlow(ETaskType::Feature, {});
        QCOMPARE(aResolved, CStageMachine::GetFlowStages(ETaskType::Feature));
        QCOMPARE(aResolved.first(), EStage::Intake);
        QCOMPARE(aResolved.last(), EStage::Test);
    }

    // 精简勾选（收集+确认+开发+审查+验证+测试）→ 6 阶段且按规范序；设计/计划/前置评审被跳过。
    void testResolveFlowSimplePreset() {
        const QList<EStage> aCustom = { EStage::Intake, EStage::ConfirmReq, EStage::Develop,
                                        EStage::CodeReview, EStage::Verify, EStage::Test };
        const QList<EStage> aFlow = ResolveFlow(ETaskType::Feature, aCustom);
        QCOMPARE(aFlow.size(), 6);
        QCOMPARE(aFlow, aCustom);
        QVERIFY(!aFlow.contains(EStage::Design));
        QVERIFY(!aFlow.contains(EStage::Plan));
        QVERIFY(!aFlow.contains(EStage::ReviewReq));
        // 流重载：ConfirmReq 直接推进 Develop（跳过中间阶段）。
        QCOMPARE(CStageMachine::NextStage(aFlow, EStage::ConfirmReq).value_or(EStage::Intake),
                 EStage::Develop);
        // 末阶段 Test → nullopt（任务完成）。
        QVERIFY(!CStageMachine::NextStage(aFlow, EStage::Test).has_value());
    }

    // Intake 强制包含：用户清单漏勾 Intake 也会被补回首阶段。
    void testResolveFlowForcesIntake() {
        const QList<EStage> aFlow = ResolveFlow(ETaskType::Feature,
                                                { EStage::Develop, EStage::CodeReview });
        QCOMPARE(aFlow.first(), EStage::Intake);
        QVERIFY(aFlow.contains(EStage::Develop));
    }

    // Bugfix 自定义流：跳过 RootCauseVerify 后 RootCause 直接进 BugFix。
    void testResolveFlowBugfixSkipsVerify() {
        const QList<EStage> aFlow = ResolveFlow(
            ETaskType::Bugfix, { EStage::Intake, EStage::ConfirmReq, EStage::RootCause,
                                 EStage::BugFix, EStage::CodeReview, EStage::Verify, EStage::Test });
        QCOMPARE(aFlow.size(), 7);
        QVERIFY(!aFlow.contains(EStage::RootCauseVerify));
        QCOMPARE(CStageMachine::NextStage(aFlow, EStage::RootCause).value_or(EStage::Intake),
                 EStage::BugFix);
    }

    // PrevStage：流内前驱；首阶段/不在流内 → nullopt。
    void testPrevStage() {
        const QList<EStage> aFlow = ResolveFlow(ETaskType::Feature,
                                                { EStage::Intake, EStage::Develop, EStage::CodeReview });
        QCOMPARE(CStageMachine::PrevStage(aFlow, EStage::CodeReview).value_or(EStage::Intake),
                 EStage::Develop);
        QVERIFY(!CStageMachine::PrevStage(aFlow, EStage::Intake).has_value());
        QVERIFY(!CStageMachine::PrevStage(aFlow, EStage::Plan).has_value());
    }

    // FilterInputs：Develop 输入按流过滤——完整流输入不变；精简流（无 Plan/Design）
    // → 只剩 requirements.md，被滤项回带。
    void testFilterInputsByFlow() {
        const SStageDef* pDev = FindStage(EStage::Develop);
        QVERIFY(pDev != nullptr);
        const QStringList aFull = FilterInputs(*pDev, CStageMachine::GetFlowStages(ETaskType::Feature));
        QCOMPARE(aFull, pDev->aInputs);
        const QList<EStage> aSimple = ResolveFlow(ETaskType::Feature,
            { EStage::Intake, EStage::ConfirmReq, EStage::Develop, EStage::CodeReview,
              EStage::Verify, EStage::Test });
        QStringList aDropped;
        const QStringList aKept = FilterInputs(*pDev, aSimple, &aDropped);
        QCOMPARE(aKept, QStringList{ QStringLiteral("requirements.md") });
        QVERIFY(aDropped.contains(QStringLiteral("plan.md")));
        QVERIFY(aDropped.contains(QStringLiteral("design.md")));
    }

    // FilterInputs 兜底：连 ConfirmReq 都没勾 → 全滤空时兜底 intake.md（防 EnsureStageInputs 弹回）。
    void testFilterInputsFallbackIntake() {
        const SStageDef* pDev = FindStage(EStage::Develop);
        QVERIFY(pDev != nullptr);
        const QList<EStage> aFlow = ResolveFlow(ETaskType::Feature,
                                                { EStage::Intake, EStage::Develop });
        const QStringList aKept = FilterInputs(*pDev, aFlow);
        QCOMPARE(aKept, QStringList{ QStringLiteral("intake.md") });
    }

    // FilterInputs：CodeReview 输入 plan.md，无 Plan 阶段时滤空 → 兜底 requirements.md（ConfirmReq 在流内）。
    void testFilterInputsCodeReview() {
        const SStageDef* pCr = FindStage(EStage::CodeReview);
        QVERIFY(pCr != nullptr);
        const QList<EStage> aFlow = ResolveFlow(ETaskType::Feature,
            { EStage::Intake, EStage::ConfirmReq, EStage::Develop, EStage::CodeReview,
              EStage::Verify, EStage::Test });
        const QStringList aKept = FilterInputs(*pCr, aFlow);
        QCOMPARE(aKept, QStringList{ QStringLiteral("requirements.md") });
    }

    // ============ 2026-09-22 助手自动重命名（AutoNameAsstNow 端到端） ============
    //   stub hermes CLI 返回两行（名称+说明）→ sigAsstAutoNameDone 回填：
    //   名称剥尾标点截 10 字、说明取第二行起并截 80 字；目标助手无既有会话时自动建会话执行。
    void asstAutoRenameFlow() {
#ifdef Q_OS_WIN
        const QString sNode = QStandardPaths::findExecutable(QStringLiteral("node"));
        if (sNode.isEmpty()) {
            QSKIP("本机无 node，跳过 stub CLI 助手自动重命名用例");
        }
        QTemporaryDir oTmp;
        QVERIFY(oTmp.isValid());
        const QString sProj = oTmp.path() + QStringLiteral("/proj");
        QDir().mkpath(sProj + QStringLiteral("/.autodev"));
        const QString sRoot = oTmp.path() + QStringLiteral("/HermesHarness");
        QVERIFY(QDir().mkpath(sRoot + QStringLiteral("/dist")));
        const QString sLog = oTmp.path() + QStringLiteral("/rename_calls.log");
        // 名称故意 12 字（验截 10）+ 尾顿号（验 TrimNamePunct 剥尾标点）；说明带尾句号。
        const QString sStubName = QStringLiteral("修复登录页面键盘焦点问题：");
        const QString sStubDesc = QStringLiteral(
            "用户在该助手中主要定位并修复了登录页的键盘焦点 bug，并补充了回归测试。");
        {
            QFile fCli(sRoot + QStringLiteral("/dist/cli.js"));
            QVERIFY(fCli.open(QIODevice::WriteOnly | QIODevice::Text));
            fCli.write(QStringLiteral(
                "let s='';process.stdin.on('data',d=>s+=d);"
                "process.stdin.on('end',()=>{"
                "require('fs').appendFileSync(%1,'===\\n'+s+'\\n');"
                "console.log(JSON.stringify({type:'session',sessionId:'stub-rn-1'}));"
                "console.log(JSON.stringify({type:'assistant',text:'stub 完成',"
                "model:'stub-model',usage:{input:10,output:5}}));"
                "console.log(JSON.stringify({type:'result',subtype:'success',"
                "sessionId:'stub-rn-1',text:%2+'\\n'+%3}));"
                "});")
                .arg(QStringLiteral("'") + sLog + QStringLiteral("'"),
                     QStringLiteral("'") + sStubName + QStringLiteral("'"),
                     QStringLiteral("'") + sStubDesc + QStringLiteral("'"))
                .toUtf8());
            fCli.close();
        }
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendHermes);
        CHermesRunner::SetHermesRoot(sRoot);
        CHermesRunner::SetHermesNodePath(sNode);
        CHermesRunner::SetHermesModel(QStringLiteral("stub-model"));
        CHermesRunner::SetHermesApiKey(QStringLiteral("sk-stub"));
        CHermesRunner::SetHermesBaseUrl(QStringLiteral("http://stub:9000"));
        CHermesRunner::SetHermesHomeOverride(oTmp.path() + QStringLiteral("/home"));

        CProjectManager stPm(nullptr);
        QVERIFY(stPm.Open(sProj));
        CTaskOrchestrator stOrch(&stPm);
        QString sDoneId;
        bool bDoneOk = false;
        QString sDoneName, sDoneDesc;
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAsstAutoNameDone,
                         [&](const QString& sId, bool bOk, const QString& sName,
                             const QString& sDesc) {
            sDoneId = sId; bDoneOk = bOk; sDoneName = sName; sDoneDesc = sDesc;
        });
        // 目标助手无既有会话：直接建会话执行（不再要求先 Submit 过）。
        QVERIFY(stOrch.AutoNameAsstNow(QStringLiteral("asst-r"),
                                       QStringLiteral("1. 修复登录页\\n2. 补充单元测试")));
        for (int iWait = 0; iWait < 600 && sDoneId.isEmpty(); ++iWait) {
            QTest::qWait(100);
        }
        QCOMPARE(sDoneId, QStringLiteral("asst-r"));
        QVERIFY(bDoneOk);
        // 名称：12 字截 10（剥尾顿号在截断前，名称仍是左起 10 字）。
        QCOMPARE(sDoneName, sStubName.left(10));
        QVERIFY(sDoneName.size() <= 10);
        // 说明：第二行起合并，剥尾句号，含关键内容，不超 80 字。
        QVERIFY(sDoneDesc.contains(QStringLiteral("键盘焦点")));
        QVERIFY(!sDoneDesc.endsWith(QLatin1Char('。')));
        QVERIFY(sDoneDesc.size() <= 80);
        // 提示词确实携带【助手命名】与素材行。
        QFile fLog(sLog);
        QVERIFY(fLog.open(QIODevice::ReadOnly));
        const QString sCalls = QString::fromUtf8(fLog.readAll());
        fLog.close();
        QVERIFY(sCalls.contains(QStringLiteral("【助手命名】")));
        QVERIFY(sCalls.contains(QStringLiteral("修复登录页")));

        // 静态配置复位（不泄漏给同进程后续用例）。
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendClaude);
        CHermesRunner::SetHermesRoot(QString());
        CHermesRunner::SetHermesNodePath(QString());
        CHermesRunner::SetHermesHomeOverride(QString());
#else
        QSKIP("非 Windows 平台跳过");
#endif // Q_OS_WIN
    }
    // ============ 2026-10-10 深度链重启预算上调（Compositer 实害二期） ============
    //   专家模式深度链轮不经 SubmitAdhoc——v4.0.309 的入口上调管不到链内：执行轮上限
    //   耗尽 → DeepChainRestart 重启时预算阶梯上调（上轮×1.5 封顶 200）。本用例
    //   （hermes stub 按轮型分流）：执行轮恒触顶（error_max_turns）→ 自动续跑 2 次 →
    //   深度链重启事件 + 「深度链重启：执行轮轮次预算自动上调 40 → 60」；重启后规划轮
    //   正常、执行轮成功收链（预算上调后 streak 清零回落由既有用例覆盖）。
    void deepChainRestartBoostsBudget() {
#ifdef Q_OS_WIN
        const QString sNode = QStandardPaths::findExecutable(QStringLiteral("node"));
        if (sNode.isEmpty()) {
            QSKIP("本机无 node，跳过深度链重启预算用例");
        }
        QTemporaryDir oTmp;
        QVERIFY(oTmp.isValid());
        const QString sProj = oTmp.path() + QStringLiteral("/proj");
        QDir().mkpath(sProj + QStringLiteral("/.autodev"));
        const QString sRoot = oTmp.path() + QStringLiteral("/HermesHarness");
        QVERIFY(QDir().mkpath(sRoot + QStringLiteral("/dist")));
        {
            QFile fCli(sRoot + QStringLiteral("/dist/cli.js"));
            QVERIFY(fCli.open(QIODevice::WriteOnly | QIODevice::Text));
            fCli.write(QStringLiteral(
                "let s='';process.stdin.on('data',d=>s+=d);"
                "process.stdin.on('end',()=>{"
                "const crypto=require('crypto');"
                "const sid='dc-'+crypto.randomBytes(3).toString('hex');"
                "const out=o=>console.log(JSON.stringify(o));"
                "if(!s.includes('专家模式·规划轮')&&!s.includes('专家模式·验证轮')"
                "&&s.includes('修复这个很重的功能问题')&&!s.includes('重启教训')){"
                // 首链执行轮（无标记，用户原文直投）：恒触顶（error_max_turns）
                "out({type:'session',sessionId:sid});"
                "out({type:'result',subtype:'error_max_turns',sessionId:sid,"
                "text:'执行未完成'});"
                "}else{"
                // 规划轮 / 验证轮 / 带重启教训的执行轮（重启后）：正常
                "let text='已完成';"
                "if(s.includes('专家模式·规划轮')){text='## 目标\\n修复\\n## 实施步骤\\n1. 改 a\\n## 验收标准\\n1. 编译过';}"
                "if(s.includes('专家模式·验证轮')){text='核验证据：全绿\\nVERIFY:PASS';}"
                "out({type:'session',sessionId:sid});"
                "out({type:'assistant',text:text,model:'stub-model',"
                "usage:{input:10,output:5}});"
                "out({type:'result',subtype:'success',sessionId:sid,text:text});}"
                "});")
                .toUtf8());
            fCli.close();
        }
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendHermes);
        CHermesRunner::SetHermesRoot(sRoot);
        CHermesRunner::SetHermesNodePath(sNode);
        CHermesRunner::SetHermesModel(QStringLiteral("stub-model"));
        CHermesRunner::SetHermesApiKey(QStringLiteral("sk-stub"));
        CHermesRunner::SetHermesBaseUrl(QStringLiteral("http://stub:9000"));
        CHermesRunner::SetHermesHomeOverride(oTmp.path() + QStringLiteral("/home"));
        CTaskOrchestrator::SetAdhocDeepOverride(1);   // 开专家模式

        CProjectManager stPm(nullptr);
        QVERIFY(stPm.Open(sProj));
        CTaskOrchestrator stOrch(&stPm);
        QStringList aKinds, aBudgets;
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocEvent,
                         [&](const QString&, const QString& sKind, const QString& sTxt) {
            aKinds.append(sKind);
            if (sKind == QStringLiteral("turns_budget")) {
                aBudgets.append(sTxt);
            }
        });
        // 提交 → 规划（正常）→ 执行（触顶×3：首轮+续跑2）→ deep_restart + 预算上调
        //   → 重启链规划/执行/验证正常 → 收链。
        stOrch.SubmitAdhoc(QStringLiteral("asst-dc"),
                           QStringLiteral("修复这个很重的功能问题"),
                           CTaskOrchestrator::PermAuto);
        for (int iWait = 0; iWait < 600 && !aKinds.contains(QStringLiteral("deep_fail")); ++iWait) {
            QTest::qWait(100);
        }
        QVERIFY(aKinds.contains(QStringLiteral("deep_restart")));
        QVERIFY(aBudgets.size() >= 1);
        QString sChainBoost;
        for (const QString& sE : aBudgets) {
            if (sE.contains(QStringLiteral("深度链重启"))) { sChainBoost = sE; break; }
        }
        QVERIFY2(!sChainBoost.isEmpty(), "无深度链重启上调事件");
        QVERIFY(sChainBoost.contains(QStringLiteral("48 → 72")));   // 评估 48 × 1.5
        // 静态配置复位。
        CTaskOrchestrator::SetAdhocDeepOverride(0);
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendClaude);
        CHermesRunner::SetHermesRoot(QString());
        CHermesRunner::SetHermesNodePath(QString());
        CHermesRunner::SetHermesHomeOverride(QString());
#else
        QSKIP("非 Windows 平台跳过");
#endif // Q_OS_WIN
    }
    // ============ 2026-10-09 触顶历史感知轮次预算（连续撞上限后下轮自动上调） ============
    //   Compositer 实害：半月 77/78 轮触顶，用户被迫反复手发「继续」——「继续」二字
    //   评估器称不出真实工作量恒 40/48。本用例（hermes node stub 按调用序号分流）：
    //   前 3 次调用回 result subtype=error_max_turns（LastWasMaxTurns → 自动续跑 2 次
    //   + 压栈断点），第 4 次（用户发「继续」）正常——断言：①断点轮无上调事件；
    //   ②「继续」轮出现上调事件 40 → 60（上轮 40×1.5，连续触顶 3 轮）；③正常完成后
    //   触顶计数回落（再发一条不上调）。④纯函数阶梯：40→60→90→135→200→200 且
    //   不低于评估值。（e2e 载体弃 claude/pi：本测试进程下 QProcess+MergedPath 环境
    //   组 cmd/node 子进程稳定 FailedToStart——测试基建特例，生产实例不受影响。）
    void adhocTurnsBudgetBoostAfterLimit() {
#ifdef Q_OS_WIN
        // —— ④ 纯函数阶梯（无 spawn，任何环境可跑）——
        QCOMPARE(CTaskOrchestrator::TurnsBudgetAfterLimitHit(40, 40), 60);
        QCOMPARE(CTaskOrchestrator::TurnsBudgetAfterLimitHit(40, 60), 90);
        QCOMPARE(CTaskOrchestrator::TurnsBudgetAfterLimitHit(48, 90), 135);
        QCOMPARE(CTaskOrchestrator::TurnsBudgetAfterLimitHit(40, 134), 200);   // 134*3/2=201 钳 200
        QCOMPARE(CTaskOrchestrator::TurnsBudgetAfterLimitHit(40, 140), 200);   // 封顶
        QCOMPARE(CTaskOrchestrator::TurnsBudgetAfterLimitHit(40, 200), 200);   // 恒顶
        QCOMPARE(CTaskOrchestrator::TurnsBudgetAfterLimitHit(120, 40), 120);   // 评估值更高取评估
        QCOMPARE(CTaskOrchestrator::TurnsBudgetAfterLimitHit(200, 40), 200);
        QCOMPARE(CTaskOrchestrator::TurnsBudgetAfterLimitHit(40, 0), 40);      // 无上轮预算防御

        const QString sNode = QStandardPaths::findExecutable(QStringLiteral("node"));
        if (sNode.isEmpty()) {
            QSKIP("本机无 node，跳过触顶预算上调用例");
        }
        // 2026-10-09 备注：排查期间本机曾现「QProcess+MergedPath 环境 spawn 间歇
        //   全灭」（未改动的 test_pirunner 同批变红佐证外部因素，后自行恢复；生产
        //   AutoCode 实例常年正常）。若再遇整批 spawn 用例变红，先跑 test_pirunner
        //   对照排除环境，勿误判本用例回归。
        QTemporaryDir oTmp;
        QVERIFY(oTmp.isValid());
        const QString sProj = oTmp.path() + QStringLiteral("/proj");
        QDir().mkpath(sProj + QStringLiteral("/.autodev"));
        const QString sRoot = oTmp.path() + QStringLiteral("/HermesHarness");
        QVERIFY(QDir().mkpath(sRoot + QStringLiteral("/dist")));
        const QString sLog = oTmp.path() + QStringLiteral("/tb_calls.log");
        // stub：日志 '===' 段数-1=调用序号；前 3 次（n=0,1,2）error_max_turns。
        {
            QFile fCli(sRoot + QStringLiteral("/dist/cli.js"));
            QVERIFY(fCli.open(QIODevice::WriteOnly | QIODevice::Text));
            fCli.write(QStringLiteral(
                "let s='';process.stdin.on('data',d=>s+=d);"
                "process.stdin.on('end',()=>{"
                "const fs=require('fs');"
                "const logf=%1;"
                "fs.appendFileSync(logf,'===\\n');"
                "let n=0;try{"
                "n=(fs.readFileSync(logf,'utf8').match(/===/g)||[]).length-1;"
                "}catch(e){}"
                "const lim=n<=2;"
                "console.log(JSON.stringify({type:'session',sessionId:'stub-tb-'+n}));"
                "console.log(JSON.stringify({type:'assistant',"
                "text:lim?'迁移工作做了很多但本轮没做完':'这一轮迁移工作已全部完成并验证通过',"
                "model:'stub-model',usage:{input:30,output:8}}));"
                "console.log(JSON.stringify({type:'result',"
                "subtype:lim?'error_max_turns':'success',"
                "sessionId:'stub-tb-'+n,"
                "text:lim?'迁移工作做了很多但本轮没做完':'这一轮迁移工作已全部完成并验证通过'}));"
                "});")
                .arg(QStringLiteral("'") + sLog + QStringLiteral("'"))
                .toUtf8());
            fCli.close();
        }
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendHermes);
        CHermesRunner::SetHermesRoot(sRoot);
        CHermesRunner::SetHermesNodePath(sNode);
        CHermesRunner::SetHermesModel(QStringLiteral("stub-model"));
        CHermesRunner::SetHermesApiKey(QStringLiteral("sk-stub"));
        CHermesRunner::SetHermesBaseUrl(QStringLiteral("http://stub:9000"));
        CHermesRunner::SetHermesHomeOverride(oTmp.path() + QStringLiteral("/home"));
        CTaskOrchestrator::SetAdhocDeepOverride(0);

        CProjectManager stPm(nullptr);
        QVERIFY(stPm.Open(sProj));
        CTaskOrchestrator stOrch(&stPm);
        int iAsstFinish = 0;
        QStringList aBudgetEvents;
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocFinished,
                         [&](const QString&) { ++iAsstFinish; });
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocEvent,
                         [&](const QString&, const QString& sKind, const QString& sTxt) {
            if (sKind == QStringLiteral("turns_budget")) {
                aBudgetEvents.append(sTxt);
            }
        });
        // ① 首条提示词：打满（调用 0）→ 自动续跑 2 次（调用 1、2）→ 压栈断点。
        stOrch.SubmitAdhoc(QStringLiteral("asst-tb"),
                           QStringLiteral("做一个很重的任务"),
                           CTaskOrchestrator::PermAuto);
        for (int iWait = 0; iWait < 300 && iAsstFinish == 0; ++iWait) {
            QTest::qWait(100);
        }
        QCOMPARE(iAsstFinish, 1);   // 断点轮已收尾（预算耗尽压栈）
        QVERIFY(aBudgetEvents.isEmpty());   // 断点期间无上调
        // ② 用户发「继续」（调用 3 正常）：上调 40 → 60（上轮 40×1.5）。
        stOrch.SubmitAdhoc(QStringLiteral("asst-tb"),
                           QStringLiteral("继续"),
                           CTaskOrchestrator::PermAuto);
        for (int iWait = 0; iWait < 300 && iAsstFinish < 2; ++iWait) {
            QTest::qWait(100);
        }
        QCOMPARE(iAsstFinish, 2);
        QCOMPARE(aBudgetEvents.size(), 1);
        QVERIFY(aBudgetEvents.at(0).contains(QStringLiteral("40 → 60")));
        QVERIFY(aBudgetEvents.at(0).contains(QStringLiteral("连续触顶 3 轮")));
        // ③ 正常完成回落：再发一条不触顶的提问 → 无新上调事件。
        stOrch.SubmitAdhoc(QStringLiteral("asst-tb"),
                           QStringLiteral("随便聊聊近况"),
                           CTaskOrchestrator::PermAuto);
        for (int iWait = 0; iWait < 300 && iAsstFinish < 3; ++iWait) {
            QTest::qWait(100);
        }
        QCOMPARE(iAsstFinish, 3);
        QCOMPARE(aBudgetEvents.size(), 1);   // 无新上调（回落）
        // 静态配置复位（不泄漏给同进程后续用例）。
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendClaude);
        CHermesRunner::SetHermesRoot(QString());
        CHermesRunner::SetHermesNodePath(QString());
        CHermesRunner::SetHermesHomeOverride(QString());
#else
        QSKIP("非 Windows 平台跳过");
#endif // Q_OS_WIN
    }
    // ============ 2026-10-09 任务命名轮瞬态崩溃自愈重试（AutoNameNow 失败重试一次） ============
    //   实害：pdfplumber 工程——命名轮 pi RPC 进程流式输出中 libuv 断言 fail-fast 崩溃
    //   （退出码 0xC0000409，非配置错误），旧版直接打 auto_name_failed、任务名永留临时名。
    //   本用例：stub CLI 第 2 次调用（命名首轮）无 result 直接 exit(3)（模拟瞬态崩溃）
    //   → auto_name_retry 事件 + 不发 sigAutoNameDone → singleShot 重入 AutoNameNow
    //   第 3 次调用正常回名称 → sigAutoNameDone(true) 任务名回填。
    void autoNameRetryAfterCrash() {
#ifdef Q_OS_WIN
        const QString sNode = QStandardPaths::findExecutable(QStringLiteral("node"));
        if (sNode.isEmpty()) {
            QSKIP("本机无 node，跳过 stub CLI 命名崩溃重试用例");
        }
        QTemporaryDir oTmp;
        QVERIFY(oTmp.isValid());
        const QString sProj = oTmp.path() + QStringLiteral("/proj");
        QDir().mkpath(sProj + QStringLiteral("/.autodev"));
        const QString sRoot = oTmp.path() + QStringLiteral("/HermesHarness");
        QVERIFY(QDir().mkpath(sRoot + QStringLiteral("/dist")));
        const QString sLog = oTmp.path() + QStringLiteral("/crash_calls.log");
        // stub：日志 '===' 段数=调用序号；n===1（命名首轮）瞬态崩溃（stderr + exit 3，
        //   无任何事件输出）；其余正常回 result。
        {
            QFile fCli(sRoot + QStringLiteral("/dist/cli.js"));
            QVERIFY(fCli.open(QIODevice::WriteOnly | QIODevice::Text));
            fCli.write(QStringLiteral(
                "let s='';process.stdin.on('data',d=>s+=d);"
                "process.stdin.on('end',()=>{"
                "const fs=require('fs');"
                "let n=0;try{const t=fs.readFileSync(%1,'utf8');"
                "n=(t.match(/===/g)||[]).length;}catch(e){}"
                "fs.appendFileSync(%1,'===\\n'+s+'\\n');"
                "if(n===1){console.error('stub transient crash');process.exit(3);}"
                "console.log(JSON.stringify({type:'session',sessionId:'stub-cr-1'}));"
                "console.log(JSON.stringify({type:'assistant',text:'stub',"
                "model:'stub-model',usage:{input:10,output:5}}));"
                "console.log(JSON.stringify({type:'result',subtype:'success',"
                "sessionId:'stub-cr-1',text:s.includes('%2')?"
                "'开发pdfplumber动态库':'已完成'}));"
                "});")
                .arg(QStringLiteral("'") + sLog + QStringLiteral("'"))
                .arg(QStringLiteral("【任务命名】"))
                .toUtf8());
            fCli.close();
        }
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendHermes);
        CHermesRunner::SetHermesRoot(sRoot);
        CHermesRunner::SetHermesNodePath(sNode);
        CHermesRunner::SetHermesModel(QStringLiteral("stub-model"));
        CHermesRunner::SetHermesApiKey(QStringLiteral("sk-stub"));
        CHermesRunner::SetHermesBaseUrl(QStringLiteral("http://stub:9000"));
        CHermesRunner::SetHermesHomeOverride(oTmp.path() + QStringLiteral("/home"));
        CTaskOrchestrator::SetAdhocDeepOverride(0);

        CProjectManager stPm(nullptr);
        QVERIFY(stPm.Open(sProj));
        CTaskOrchestrator stOrch(&stPm);
        int iDoneCount = 0;
        int iAsstFinish = 0;
        bool bDoneOk = false;
        QString sDoneName;
        bool bRetryEvent = false;
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAutoNameDone,
                         [&](CTaskInfo*, bool bOk, const QString& sName) {
            ++iDoneCount; bDoneOk = bOk; sDoneName = sName;
        });
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocFinished,
                         [&](const QString&) { ++iAsstFinish; });
        QObject::connect(&stOrch, &CTaskOrchestrator::sigStageEvent,
                         [&](CTaskInfo*, const QString& sKind, const QString& sTxt) {
            if (sKind == QStringLiteral("auto_name_retry")) {
                bRetryEvent = true;
            }
        });
        // ① 用户轮先跑完（第 1 次调用 n=0 正常）——建出空闲会话供命名轮借用。
        stOrch.SubmitAdhoc(QStringLiteral("asst-cr"),
                           QStringLiteral("正常处理这个请求"),
                           CTaskOrchestrator::PermReadOnly);
        for (int iWait = 0; iWait < 200 && iAsstFinish == 0; ++iWait) {
            QTest::qWait(100);
        }
        QCOMPARE(iAsstFinish, 1);   // 用户轮已结束（会话空闲）
        // ② 任务命名首轮（第 2 次调用 n=1）瞬态崩溃 → auto_name_retry + 不发 done。
        CTaskInfo* pTask = new CTaskInfo(&stOrch);
        pTask->SetId(QStringLiteral("crash01"));
        pTask->SetUserRequest(QStringLiteral("部署并且编译 pdfplumber 成纯C动态库"));
        QVERIFY(stOrch.AutoNameNow(pTask, QStringLiteral("asst-cr")));
        for (int iWait = 0; iWait < 200 && !bRetryEvent; ++iWait) {
            QTest::qWait(100);
        }
        QVERIFY(bRetryEvent);       // 崩溃已被捕获并自动重试
        QCOMPARE(iDoneCount, 0);    // 重试期间未发 sigAutoNameDone
        // ③ 重试轮（第 3 次调用 n=2 正常）回填成功。
        for (int iWait = 0; iWait < 200 && iDoneCount == 0; ++iWait) {
            QTest::qWait(100);
        }
        QCOMPARE(iDoneCount, 1);
        QVERIFY(bDoneOk);
        QCOMPARE(sDoneName, QStringLiteral("开发pdfplumber动态库"));
        QCOMPARE(pTask->Name(), QStringLiteral("开发pdfplumber动态库"));
        // ③ stub 进程无残留。
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendClaude);
        CHermesRunner::SetHermesRoot(QString());
        CHermesRunner::SetHermesNodePath(QString());
        CHermesRunner::SetHermesHomeOverride(QString());
#else
        QSKIP("非 Windows 平台跳过");
#endif // Q_OS_WIN
    }

    // ============ 2026-10-03 自动命名忙等待（AutoNameAsstNow 全忙排队至空闲） ============
    //   实害：HarnessGatewayPlugin 单助手工程——収尾自动命名在 sigAdhocFinished 同步链里
    //   跑，目标 runner 尚未退净被误判「忙」且无空闲会话可借 → 旧版直接 false 打
    //   「✗ 无可用的空闲助手会话」。本用例：慢 stub 轮占住会话 → AutoNameAsstNow 返回
    //   true（已受理）+ auto_name_wait 事件 + 不立即 done；轮结束退净后 3s 重查自动启动
    //   命名轮回填成功；StopAdhoc 取消排队（不再冒命名轮）。
    void autoNameBusyWaitUntilIdle() {
#ifdef Q_OS_WIN
        const QString sNode = QStandardPaths::findExecutable(QStringLiteral("node"));
        if (sNode.isEmpty()) {
            QSKIP("本机无 node，跳过 stub CLI 命名忙等待用例");
        }
        QTemporaryDir oTmp;
        QVERIFY(oTmp.isValid());
        const QString sProj = oTmp.path() + QStringLiteral("/proj");
        QDir().mkpath(sProj + QStringLiteral("/.autodev"));
        const QString sRoot = oTmp.path() + QStringLiteral("/HermesHarness");
        QVERIFY(QDir().mkpath(sRoot + QStringLiteral("/dist")));
        const QString sLog = oTmp.path() + QStringLiteral("/busy_calls.log");
        // 慢 stub：读入 stdin 后延时 4s 才输出 result（模拟长轮/收尾退净窗口）；命名轮
        //   因提示词含【助手命名】走快路径立即回两行。
        {
            QFile fCli(sRoot + QStringLiteral("/dist/cli.js"));
            QVERIFY(fCli.open(QIODevice::WriteOnly | QIODevice::Text));
            fCli.write(QStringLiteral(
                "let s='';process.stdin.on('data',d=>s+=d);"
                "process.stdin.on('end',()=>{"
                "require('fs').appendFileSync(%1,'===\\n'+s+'\\n');"
                "const bName=s.includes('【助手命名】');"
                "const emit=()=>{"
                "console.log(JSON.stringify({type:'session',sessionId:'stub-bw-1'}));"
                "console.log(JSON.stringify({type:'assistant',text:'stub',"
                "model:'stub-model',usage:{input:10,output:5}}));"
                "console.log(JSON.stringify({type:'result',subtype:'success',"
                "sessionId:'stub-bw-1',text:bName?"
                "('延迟命名测试\\n'+'用户在该助手中验证忙等待机制。')"
                ":'已完成'}));};"
                "if(bName){emit();}else{setTimeout(emit,4000);}"
                "});")
                .arg(QStringLiteral("'") + sLog + QStringLiteral("'"))
                .toUtf8());
            fCli.close();
        }
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendHermes);
        CHermesRunner::SetHermesRoot(sRoot);
        CHermesRunner::SetHermesNodePath(sNode);
        CHermesRunner::SetHermesModel(QStringLiteral("stub-model"));
        CHermesRunner::SetHermesApiKey(QStringLiteral("sk-stub"));
        CHermesRunner::SetHermesBaseUrl(QStringLiteral("http://stub:9000"));
        CHermesRunner::SetHermesHomeOverride(oTmp.path() + QStringLiteral("/home"));
        CTaskOrchestrator::SetAdhocDeepOverride(0);   // 关专家模式：只读轮直投，不进深度链

        CProjectManager stPm(nullptr);
        QVERIFY(stPm.Open(sProj));
        CTaskOrchestrator stOrch(&stPm);
        QString sDoneId;
        int iDoneCount = 0;
        bool bDoneOk = false;
        QString sDoneName;
        bool bWaitEvent = false;
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAsstAutoNameDone,
                         [&](const QString& sId, bool bOk, const QString& sName,
                             const QString&) {
            ++iDoneCount; sDoneId = sId; bDoneOk = bOk; sDoneName = sName;
        });
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocEvent,
                         [&](const QString&, const QString& sKind, const QString&) {
            if (sKind == QStringLiteral("auto_name_wait")) {
                bWaitEvent = true;
            }
        });
        // ① 慢轮占住 asst-busy 会话（4s 后才结束）。
        stOrch.SubmitAdhoc(QStringLiteral("asst-busy"),
                           QStringLiteral("慢慢处理这个请求"),
                           CTaskOrchestrator::PermReadOnly);
        QTest::qWait(1500);   // 确保轮在跑（fnBusy 判忙）
        // ② 忙且无空闲会话可借：不再 false，置等待 + 事件行 + 返回 true。
        QVERIFY(stOrch.AutoNameAsstNow(QStringLiteral("asst-busy"),
                                       QStringLiteral("1. 忙等待验证")));
        QVERIFY(bWaitEvent);
        QCOMPARE(iDoneCount, 0);   // 未立即回填（在排队）
        // ③ 轮结束退净 + 3s 重查 → 命名轮自动启动并回填成功。
        for (int iWait = 0; iWait < 200 && iDoneCount == 0; ++iWait) {
            QTest::qWait(100);
        }
        QCOMPARE(iDoneCount, 1);
        QCOMPARE(sDoneId, QStringLiteral("asst-busy"));
        QVERIFY(bDoneOk);
        QCOMPARE(sDoneName, QStringLiteral("延迟命名测试"));
        // ④ Stop 取消：独立编排器实例（会话表内只有 asst-stop，无其他空闲会话可借，
        //   确保走排队路径而非借道 asst-busy 的空闲会话）→ 排队 → StopAdhoc → 重试点
        //   （3s）后不启动命名。
        {
            CTaskOrchestrator stOrch2(&stPm);
            QString sDoneId2;
            QObject::connect(&stOrch2, &CTaskOrchestrator::sigAsstAutoNameDone,
                             [&](const QString& sId, bool, const QString&, const QString&) {
                sDoneId2 = sId;
            });
            stOrch2.SubmitAdhoc(QStringLiteral("asst-stop"),
                                QStringLiteral("停止验证轮"),
                                CTaskOrchestrator::PermReadOnly);
            QTest::qWait(1500);
            QVERIFY(stOrch2.AutoNameAsstNow(QStringLiteral("asst-stop"),
                                            QStringLiteral("1. 停止取消验证")));
            stOrch2.StopAdhoc(QStringLiteral("asst-stop"));
            QTest::qWait(5000);   // 覆盖 3s 重查点
            QVERIFY(sDoneId2.isEmpty());   // 未回填（等待已被取消）
        }
        // 进程调用数恰 3：两轮 Submit + asst-busy 命名轮（asst-stop 被取消未起命名）。
        QFile fLog(sLog);
        QVERIFY(fLog.open(QIODevice::ReadOnly));
        const int iCalls = QString::fromUtf8(fLog.readAll())
                               .count(QStringLiteral("==="));
        fLog.close();
        QCOMPARE(iCalls, 3);

        // 静态配置复位（不泄漏给同进程后续用例）。
        CTaskOrchestrator::SetAdhocDeepOverride(-1);
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendClaude);
        CHermesRunner::SetHermesRoot(QString());
        CHermesRunner::SetHermesNodePath(QString());
        CHermesRunner::SetHermesHomeOverride(QString());
#else
        QSKIP("非 Windows 平台跳过");
#endif // Q_OS_WIN
    }

    // ============ 2026-10-08 提示词超限提炼（RefinePromptAsstNow 全链） ============
    //   面板闸门超限上抛 → 一次性只读提炼轮（fork 分支）→ 提炼稿回投 SubmitAdhoc
    //   正常提交。stub：含【提示词提炼】的轮回「提炼后的短提示词」，其余回「普通完成」；
    //   断言：refine_start/refine_done 事件、恰 2 次进程调用、第 2 次提交的提示词
    //   = 提炼稿（不含提炼指令头）。
    void promptRefineRoundTrip() {
#ifdef Q_OS_WIN
        const QString sNode = QStandardPaths::findExecutable(QStringLiteral("node"));
        if (sNode.isEmpty()) {
            QSKIP("本机无 node，跳过 stub CLI 提炼用例");
        }
        QTemporaryDir oTmp;
        QVERIFY(oTmp.isValid());
        const QString sProj = oTmp.path() + QStringLiteral("/proj");
        QDir().mkpath(sProj + QStringLiteral("/.autodev"));
        const QString sRoot = oTmp.path() + QStringLiteral("/HermesHarness");
        QVERIFY(QDir().mkpath(sRoot + QStringLiteral("/dist")));
        const QString sLog = oTmp.path() + QStringLiteral("/refine_calls.log");
        {
            QFile fCli(sRoot + QStringLiteral("/dist/cli.js"));
            QVERIFY(fCli.open(QIODevice::WriteOnly | QIODevice::Text));
            fCli.write(QStringLiteral(
                "let s='';process.stdin.on('data',d=>s+=d);"
                "process.stdin.on('end',()=>{"
                "require('fs').appendFileSync(%1,'===\\n'+s+'\\n');"
                "const bRefine=s.includes('【提示词提炼】');"
                "console.log(JSON.stringify({type:'session',sessionId:'stub-rf-1'}));"
                "console.log(JSON.stringify({type:'assistant',text:'stub',"
                "model:'stub-model',usage:{input:10,output:5}}));"
                "console.log(JSON.stringify({type:'result',subtype:'success',"
                "sessionId:'stub-rf-1',text:bRefine?"
                "'提炼后的短提示词：分三步完成重构并自测':'普通完成'}));"
                "});")
                .arg(QStringLiteral("'") + sLog + QStringLiteral("'"))
                .toUtf8());
            fCli.close();
        }
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendHermes);
        CHermesRunner::SetHermesRoot(sRoot);
        CHermesRunner::SetHermesNodePath(sNode);
        CHermesRunner::SetHermesModel(QStringLiteral("stub-model"));
        CHermesRunner::SetHermesApiKey(QStringLiteral("sk-stub"));
        CHermesRunner::SetHermesBaseUrl(QStringLiteral("http://stub:9000"));
        CHermesRunner::SetHermesHomeOverride(oTmp.path() + QStringLiteral("/home"));
        CTaskOrchestrator::SetAdhocDeepOverride(0);

        CProjectManager stPm(nullptr);
        QVERIFY(stPm.Open(sProj));
        CTaskOrchestrator stOrch(&stPm);
        bool bStartEvt = false;
        bool bDoneEvt = false;
        QStringList aEvtKinds;
        QObject::connect(&stOrch, &CTaskOrchestrator::sigAdhocEvent,
                         [&](const QString&, const QString& sKind, const QString& sMsg) {
            aEvtKinds << (sKind + QStringLiteral(" | ") + sMsg.left(400));
            if (sKind == QStringLiteral("refine_start")) { bStartEvt = true; }
            if (sKind == QStringLiteral("refine_done")) { bDoneEvt = true; }
        });
        // 原文 300 CJK（估算 300 > 上限 50）：触发提炼。
        const QString sOriginal(300, QChar(0x539F));   // 「原」×300
        stOrch.RefinePromptAsstNow(QStringLiteral("asst-rf"), sOriginal, 50,
                                   CTaskOrchestrator::PermAuto);
        QVERIFY(bStartEvt);   // 提炼轮同步受理并起跑
        // 等提炼轮 + 回投提交轮两次进程调用都落地（快 stub，秒级）。
        int iSegs = 0;
        for (int iWait = 0; iWait < 200; ++iWait) {
            QTest::qWait(100);
            QFile fLog(sLog);
            if (fLog.open(QIODevice::ReadOnly)) {
                iSegs = QString::fromUtf8(fLog.readAll())
                            .count(QStringLiteral("==="));
                fLog.close();
            }
            if (bDoneEvt && iSegs >= 2) { break; }
        }
        QVERIFY2(bDoneEvt, qPrintable(aEvtKinds.join(QStringLiteral("\n"))));
        QCOMPARE(iSegs, 2);   // 恰两次：提炼轮 + 提炼稿提交轮
        QFile fLog(sLog);
        QVERIFY(fLog.open(QIODevice::ReadOnly));
        const QStringList aSegs = QString::fromUtf8(fLog.readAll())
                                      .split(QStringLiteral("==="));
        fLog.close();
        QVERIFY(aSegs.size() >= 3);
        QVERIFY(aSegs.at(1).contains(QStringLiteral("【提示词提炼】")));   // 第 1 轮含指令头+原文
        QVERIFY(aSegs.at(1).contains(sOriginal.left(20)));
        QVERIFY(aSegs.at(2).contains(
            QStringLiteral("提炼后的短提示词")));   // 第 2 轮提交的是提炼稿
        QVERIFY(!aSegs.at(2).contains(QStringLiteral("【提示词提炼】")));

        // 静态配置复位。
        CTaskOrchestrator::SetAdhocDeepOverride(-1);
        CAgentRunnerFactory::SetBackend(CAgentRunnerFactory::BackendClaude);
        CHermesRunner::SetHermesRoot(QString());
        CHermesRunner::SetHermesNodePath(QString());
        CHermesRunner::SetHermesHomeOverride(QString());
#else
        QSKIP("非 Windows 平台跳过");
#endif // Q_OS_WIN
    }
};

QTEST_MAIN(CTestVerifyFlow)
#include "test_verify_flow.moc"
