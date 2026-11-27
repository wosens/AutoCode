// CShellRecent.h —— Windows「最近使用」系统集成（2026-11-27）
// ============================================================================
// 需求：打开工程时遵循 Windows 打开文件的通用规则——
//   1) 开始菜单「文档/最近的文件」（及资源管理器快速访问）可见打开过的工程；
//   2) 任务栏右键 AutoCode 图标的跳转列表（Jump List）可见最近工程，点击直达。
// 工程是【目录】而非文件，系统「最近」类别只认文件关联注册，故任务栏走
// 自定义类别（ICustomDestinationList + AppendCategory），条目形如
//   <本exe> --project "<工程目录>"   （main.cpp --project 参数解析配套）。
// 全部 best-effort：失败仅 qDebug，绝不影响工程打开主流程。
#pragma once

#include <QString>
#include <QStringList>

class CShellRecent {
public:
    // 显式 AppUserModelID：按 exe 完整路径哈希派生——不同部署副本（Execute /
    // Execute - 副本、AutoCode.exe / AutoCode1.exe）各自独立，同 exe 多实例共用，
    // 与系统默认「按 exe 路径分组」的任务栏形态保持一致。须在任何窗口创建前
    // 调用一次（main.cpp 于 QApplication 构造后立即调用）。
    static void SetProcessAppUserModelID();

    // 工程目录 → SHAddToRecentDocs：开始菜单最近文档 + 资源管理器快速访问。
    // 目录也是合法最近项；Low 完整性进程写 %APPDATA%\Recent 可能被拒，静默即可。
    static void AddProjectToShellRecent(const QString& a_sDir);

    // 以 MRU 重建任务栏跳转列表「最近打开的工程」类别：最多 10 条、跳过已不
    // 存在的目录、显示名写 PKEY_Title（默认取目标文件名会全是 AutoCode）。
    // 空表也提交（BeginList/CommitList 全量重建 = 清空自定义类别残项）。
    // AppID 与进程显式 AppID 一致，否则跳转列表挂不上任务栏按钮。
    static void UpdateProjectJumpList(const QStringList& a_aDirs);
};
