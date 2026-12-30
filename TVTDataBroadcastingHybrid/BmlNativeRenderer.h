#pragma once
// BML自前レンダラー 第1段階基盤 (2026-12-30)
// QuickJS-NG ホスト層スタブ + Direct2D レイヤードオーバーレイ。
// CSSカスケード/レイアウト/ペイント本体は次段階 (未実装)。
// ini BmlRenderer=native のときだけ初期化され、失敗時はWebView2へ
// フォールバックする。既定 (webview) では一切生成されない。
#include <windows.h>
#include <string>

struct JSRuntime;
struct JSContext;
struct ID2D1Factory;
struct IDWriteFactory;

class BmlNativeRenderer
{
public:
    BmlNativeRenderer() = default;
    ~BmlNativeRenderer();
    BmlNativeRenderer(const BmlNativeRenderer&) = delete;
    BmlNativeRenderer& operator=(const BmlNativeRenderer&) = delete;

    // parent: 映像コンテナウィンドウ。失敗時は error に理由を入れて false。
    bool Initialize(HWND parent, std::wstring& error);
    void Shutdown();
    // 親サイズ変化時に呼ぶ。サイズ不変なら何もしない。
    void Resize();
    bool IsActive() const { return active; }

private:
    bool InitQuickJs(std::wstring& error);
    bool InitOverlay(HWND parent, std::wstring& error);
    bool RenderBadge();
    static LRESULT CALLBACK OverlayWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

    bool active = false;
    HWND hParent = nullptr;
    HWND hOverlay = nullptr;
    int lastWidth = 0;
    int lastHeight = 0;
    JSRuntime* jsRuntime = nullptr;
    JSContext* jsContext = nullptr;
    ID2D1Factory* d2dFactory = nullptr;
    IDWriteFactory* dwriteFactory = nullptr;
};
