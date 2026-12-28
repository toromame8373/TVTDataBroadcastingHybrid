#pragma once
#include <functional>

class NVRAMSettingsDialog
{
    wil::com_ptr<ICoreWebView2> webView;
    HWND hDlg = nullptr;
    // 「すべて削除」でBML保存領域以外 (HTML5ストレージ・予約・Greg・
    // WebView2プロファイル等) も対象にするためのコールバック。
    // 結果の内訳をreportに書き、完全削除できた場合にtrueを返す。
    std::function<bool(std::wstring& report)> deleteAllCallback;
    HRESULT ReadNVRAM(std::function<HRESULT(HRESULT, nlohmann::json&)> callback, const char* filename, const char* structure);
public:
    static INT_PTR CALLBACK DlgProc(HWND hDlg, UINT uMsg, WPARAM wParam, LPARAM lParam, void* pClientData);
    NVRAMSettingsDialog(wil::com_ptr<ICoreWebView2> webView) : webView(webView) {}
    NVRAMSettingsDialog(wil::com_ptr<ICoreWebView2> webView,
        std::function<bool(std::wstring& report)> deleteAllCallback)
        : webView(webView), deleteAllCallback(std::move(deleteAllCallback)) {}
    NVRAMSettingsDialog(const NVRAMSettingsDialog&) = delete;
    NVRAMSettingsDialog& operator=(const NVRAMSettingsDialog&) = delete;
};
