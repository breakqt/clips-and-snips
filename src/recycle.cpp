#include "recycle.h"
#include "common.h"
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

namespace {
// Windows deletes for good where there is no Recycle Bin (network drives, files too large for it).
// This hears of it beforehand and refuses.
struct OnlyRecycle : winrt::implements<OnlyRecycle, IFileOperationProgressSink> {
    bool refused = false, recycled = false;

    HRESULT __stdcall PreDeleteItem(DWORD flags, IShellItem*) noexcept override {
        if (flags & TSF_DELETE_RECYCLE_IF_POSSIBLE) return S_OK;
        refused = true;
        return E_ABORT;
    }
    HRESULT __stdcall PostDeleteItem(DWORD, IShellItem*, HRESULT hr, IShellItem* inBin) noexcept override {
        recycled = SUCCEEDED(hr) && inBin;
        return S_OK;
    }
    HRESULT __stdcall StartOperations() noexcept override { return S_OK; }
    HRESULT __stdcall FinishOperations(HRESULT) noexcept override { return S_OK; }
    HRESULT __stdcall PreRenameItem(DWORD, IShellItem*, LPCWSTR) noexcept override { return S_OK; }
    HRESULT __stdcall PostRenameItem(DWORD, IShellItem*, LPCWSTR, HRESULT, IShellItem*) noexcept override { return S_OK; }
    HRESULT __stdcall PreMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) noexcept override { return S_OK; }
    HRESULT __stdcall PostMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) noexcept override { return S_OK; }
    HRESULT __stdcall PreCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) noexcept override { return S_OK; }
    HRESULT __stdcall PostCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) noexcept override { return S_OK; }
    HRESULT __stdcall PreNewItem(DWORD, IShellItem*, LPCWSTR) noexcept override { return S_OK; }
    HRESULT __stdcall PostNewItem(DWORD, IShellItem*, LPCWSTR, LPCWSTR, DWORD, HRESULT, IShellItem*) noexcept override { return S_OK; }
    HRESULT __stdcall UpdateProgress(UINT, UINT) noexcept override { return S_OK; }
    HRESULT __stdcall ResetTimer() noexcept override { return S_OK; }
    HRESULT __stdcall PauseTimer() noexcept override { return S_OK; }
    HRESULT __stdcall ResumeTimer() noexcept override { return S_OK; }
};
}  // namespace

void recycle(const std::filesystem::path& file) {
    com_ptr<IFileOperation> op;
    com_ptr<IShellItem> item;
    check(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(op.put())), "Recycle Bin");
    check(SHCreateItemFromParsingName(file.c_str(), nullptr, IID_PPV_ARGS(item.put())), "find the file");
    const auto sink = winrt::make_self<OnlyRecycle>();
    check(op->SetOperationFlags(FOF_NO_UI | FOFX_RECYCLEONDELETE | FOFX_EARLYFAILURE), "Recycle Bin");
    check(op->DeleteItem(item.get(), sink.as<IFileOperationProgressSink>().get()), "Recycle Bin");
    const HRESULT hr = op->PerformOperations();
    if (sink->refused) throw std::runtime_error("this drive has no Recycle Bin for it");
    std::error_code ec;
    if (std::filesystem::exists(file, ec) || ec) {
        if (hr == HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION) || SUCCEEDED(hr)) throw std::runtime_error("the file is in use");
        check(hr, "Recycle Bin");
    }
    if (!sink->recycled) throw std::runtime_error("Windows didn't say that it went to the Recycle Bin");
}
