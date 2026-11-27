// CShellRecent.cpp —— 实现见 CShellRecent.h 头注释（2026-11-27 Windows 最近使用集成）
#include "CShellRecent.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDebug>
#include <QDir>
#include <QFileInfo>

#include <windows.h>
#include <shellapi.h>     // SHARD_* 常量（WIN32_LEAN_AND_MEAN 下 windows.h 不自帶）
#include <shlobj.h>      // SHAddToRecentDocs（SDK 10.0.26100 起 shellapi.h 不再声明，经 ShlObj_core.h 提供）
#include <shobjidl.h>     // ICustomDestinationList / SetCurrentProcessExplicitAppUserModelID
#include <shlguid.h>      // CLSID_ShellLink
#include <objectarray.h>  // IObjectCollection / CLSID_EnumerableObjectCollection
#include <propkey.h>      // PKEY_Title
#include <propvarutil.h>  // InitPropVariantFromString / PropVariantClear

namespace {

// 跳转列表单类别容量上限（BeginList 的 uMinSlots 亦为 10 量级，超出不显示）
const int kJumpListMaxEntries = 10;

// AppID = "SunVision.AutoCode." + exe 完整路径 SHA1 前 16 hex：部署副本各自独立、
// 同 exe 多实例共用（见头注释）。稳定可复现——重启/升级后跳转列表仍挂同一键。
QString MakeAppId() {
    const QString sExe = QCoreApplication::applicationFilePath().toLower();
    const QByteArray aHex = QCryptographicHash::hash(
        sExe.toUtf8(), QCryptographicHash::Sha1).toHex().left(16);
    return QStringLiteral("SunVision.AutoCode.") + QString::fromLatin1(aHex);
}

} // namespace

void CShellRecent::SetProcessAppUserModelID() {
    const QString sAppId = MakeAppId();
    if (FAILED(SetCurrentProcessExplicitAppUserModelID(
            reinterpret_cast<PCWSTR>(sAppId.utf16())))) {
        qDebug() << "[CShellRecent] SetCurrentProcessExplicitAppUserModelID failed:"
                 << sAppId;
    }
}

void CShellRecent::AddProjectToShellRecent(const QString& a_sDir) {
    if (a_sDir.isEmpty() || !QDir(a_sDir).exists()) {
        return;
    }
    // SHARD_PATHW = 按 Unicode 路径注册（中文工程名安全）；重复注册由系统去重置顶
    SHAddToRecentDocs(SHARD_PATHW, a_sDir.toStdWString().c_str());
}

void CShellRecent::UpdateProjectJumpList(const QStringList& a_aDirs) {
    ICustomDestinationList* pList = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_DestinationList, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&pList));
    if (FAILED(hr) || pList == nullptr) {
        qDebug() << "[CShellRecent] DestinationList unavailable:" << Qt::hex << int(hr);
        return;
    }
    if (FAILED(pList->SetAppID(reinterpret_cast<PCWSTR>(MakeAppId().utf16())))) {
        pList->Release();
        return;
    }
    IObjectArray* pRemoved = nullptr;
    UINT uMinSlots = 0;
    hr = pList->BeginList(&uMinSlots, IID_PPV_ARGS(&pRemoved));
    if (pRemoved != nullptr) {
        pRemoved->Release();   // 固定（pinned）槽不动，只重建自定义类别
    }
    if (FAILED(hr)) {
        qDebug() << "[CShellRecent] BeginList failed:" << Qt::hex << int(hr);
        pList->Release();
        return;
    }

    IObjectCollection* pColl = nullptr;
    hr = CoCreateInstance(CLSID_EnumerableObjectCollection, nullptr, CLSCTX_INPROC_SERVER,
                          IID_PPV_ARGS(&pColl));
    if (FAILED(hr) || pColl == nullptr) {
        pList->Release();
        return;
    }
    const QString sExe = QCoreApplication::applicationFilePath();
    int iAdded = 0;
    for (const QString& sDir : a_aDirs) {
        if (iAdded >= kJumpListMaxEntries) {
            break;
        }
        if (!QDir(sDir).exists()) {
            continue;   // 已删除/移动的工程不再出现在跳转列表
        }
        const QString sName = QFileInfo(sDir).fileName();   // 显示名 = 目录名
        IShellLinkW* pLink = nullptr;
        if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&pLink))) || pLink == nullptr) {
            continue;
        }
        const std::wstring sExeW = sExe.toStdWString();
        const std::wstring sArgsW = QStringLiteral("--project \"%1\"").arg(sDir).toStdWString();
        const std::wstring sDirW = QDir::toNativeSeparators(sDir).toStdWString();
        pLink->SetPath(sExeW.c_str());
        pLink->SetArguments(sArgsW.c_str());
        pLink->SetDescription(sDirW.c_str());   // 悬停提示 = 工程完整路径
        pLink->SetIconLocation(sExeW.c_str(), 0);
        pLink->SetShowCmd(SW_SHOWNORMAL);
        // 显示名默认取目标文件名（全是 AutoCode）——必须显式写 PKEY_Title
        IPropertyStore* pStore = nullptr;
        if (SUCCEEDED(pLink->QueryInterface(IID_PPV_ARGS(&pStore))) && pStore != nullptr) {
            PROPVARIANT stTitle;
            if (SUCCEEDED(InitPropVariantFromString(
                    reinterpret_cast<PCWSTR>(sName.utf16()), &stTitle))) {
                if (SUCCEEDED(pStore->SetValue(PKEY_Title, stTitle))) {
                    pStore->Commit();
                }
                PropVariantClear(&stTitle);
            }
            pStore->Release();
        }
        pColl->AddObject(pLink);
        pLink->Release();
        ++iAdded;
    }
    IObjectArray* pArr = nullptr;
    if (SUCCEEDED(pColl->QueryInterface(IID_PPV_ARGS(&pArr))) && pArr != nullptr) {
        pList->AppendCategory(reinterpret_cast<PCWSTR>(
            QStringLiteral("最近打开的工程").utf16()), pArr);
        pArr->Release();
    }
    pColl->Release();
    if (FAILED(pList->CommitList())) {
        qDebug() << "[CShellRecent] CommitList failed";
    }
    pList->Release();
}
