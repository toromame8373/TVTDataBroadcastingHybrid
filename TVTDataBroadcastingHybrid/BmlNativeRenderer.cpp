#include "pch.h"
#include "BmlNativeRenderer.h"
#include <d2d1.h>
#include <dwrite.h>
extern "C" {
#include "thirdparty/quickjs/quickjs.h"
}

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")

namespace
{
    const wchar_t* kOverlayClass = L"TVTDataBroadcastingHybrid BmlNativeOverlay";

    // ホスト層スタブ: JS側から呼べる最小API。次段階でDOMシムへ拡張する。
    JSValue HostLog(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
    {
        if (argc >= 1)
        {
            const char* s = JS_ToCString(ctx, argv[0]);
            if (s)
            {
                OutputDebugStringA("[BmlNative] ");
                OutputDebugStringA(s);
                OutputDebugStringA("\n");
                JS_FreeCString(ctx, s);
            }
        }
        return JS_UNDEFINED;
    }

    const char* kHostStubScript =
        "globalThis.__bmlNative = { stage: 1, renderer: 'native' };\n"
        // DOMシムの入口だけ用意する (CSS/レイアウト本体は次段階で未実装)
        "globalThis.window = globalThis;\n"
        "globalThis.document = { documentElement: null, body: null };\n"
        "globalThis.navigator = { userAgent: 'TVTDataBroadcastingHybrid/BmlNative' };\n";
}

BmlNativeRenderer::~BmlNativeRenderer()
{
    Shutdown();
}

bool BmlNativeRenderer::Initialize(HWND parent, std::wstring& error)
{
    if (active)
    {
        return true;
    }
    if (!parent || !IsWindow(parent))
    {
        error = L"親ウィンドウがありません";
        return false;
    }
    if (!InitQuickJs(error))
    {
        Shutdown();
        return false;
    }
    if (!InitOverlay(parent, error))
    {
        Shutdown();
        return false;
    }
    active = true;
    return true;
}

bool BmlNativeRenderer::InitQuickJs(std::wstring& error)
{
    jsRuntime = JS_NewRuntime();
    if (!jsRuntime)
    {
        error = L"QuickJSランタイムを生成できませんでした";
        return false;
    }
    // 24時間運用前提の上限 (暴走スクリプトでプラグイン全体を落とさない)
    JS_SetMemoryLimit(jsRuntime, 64 * 1024 * 1024);
    JS_SetMaxStackSize(jsRuntime, 1024 * 1024);
    jsContext = JS_NewContext(jsRuntime);
    if (!jsContext)
    {
        error = L"QuickJSコンテキストを生成できませんでした";
        return false;
    }
    JSValue global = JS_GetGlobalObject(jsContext);
    JSValue native = JS_NewObject(jsContext);
    JS_SetPropertyStr(jsContext, native, "log",
        JS_NewCFunction(jsContext, HostLog, "log", 1));
    JS_SetPropertyStr(jsContext, global, "__bmlNativeHost", native);
    JS_FreeValue(jsContext, global);

    JSValue result = JS_Eval(jsContext, kHostStubScript,
        strlen(kHostStubScript), "<bml-native-host>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(result))
    {
        JS_FreeValue(jsContext, result);
        error = L"ホスト層スタブの初期化に失敗しました";
        return false;
    }
    JS_FreeValue(jsContext, result);
    // 自己診断: エンジンが実際に評価できること
    const char* probe = "1 + 2";
    result = JS_Eval(jsContext, probe, strlen(probe), "<probe>", JS_EVAL_TYPE_GLOBAL);
    int32_t value = 0;
    bool ok = !JS_IsException(result) && JS_ToInt32(jsContext, &value, result) == 0 && value == 3;
    JS_FreeValue(jsContext, result);
    if (!ok)
    {
        error = L"QuickJS自己診断に失敗しました";
        return false;
    }
    return true;
}

bool BmlNativeRenderer::InitOverlay(HWND parent, std::wstring& error)
{
    HRESULT hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &d2dFactory);
    if (FAILED(hr) || !d2dFactory)
    {
        error = L"Direct2Dファクトリを生成できませんでした";
        return false;
    }
    hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED,
        __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(&dwriteFactory));
    if (FAILED(hr) || !dwriteFactory)
    {
        error = L"DirectWriteファクトリを生成できませんでした";
        return false;
    }
    HINSTANCE hInst = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(parent, GWLP_HINSTANCE));
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = OverlayWndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = kOverlayClass;
    RegisterClassExW(&wc); // 登録済みでも失敗を無視する

    RECT rect = {};
    GetClientRect(parent, &rect);
    int width = rect.right - rect.left;
    int height = rect.bottom - rect.top;
    if (width <= 0 || height <= 0)
    {
        width = 640;
        height = 360;
    }
    // WS_EX_LAYERED子ウィンドウ (Win8以降) + UpdateLayeredWindow(ULW_ALPHA)
    hOverlay = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE,
        kOverlayClass, nullptr,
        WS_CHILD | WS_VISIBLE,
        0, 0, width, height,
        parent, nullptr, hInst, this);
    if (!hOverlay)
    {
        error = L"オーバーレイウィンドウを生成できませんでした";
        return false;
    }
    hParent = parent;
    lastWidth = width;
    lastHeight = height;
    if (!RenderBadge())
    {
        error = L"オーバーレイ描画に失敗しました";
        return false;
    }
    return true;
}

bool BmlNativeRenderer::RenderBadge()
{
    if (!hOverlay || !d2dFactory || !dwriteFactory)
    {
        return false;
    }
    int width = lastWidth;
    int height = lastHeight;
    if (width <= 0 || height <= 0)
    {
        return false;
    }
    HDC hdcScreen = GetDC(nullptr);
    HDC hdcMem = CreateCompatibleDC(hdcScreen);
    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height; // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP hBitmap = CreateDIBSection(hdcMem, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!hBitmap)
    {
        DeleteDC(hdcMem);
        ReleaseDC(nullptr, hdcScreen);
        return false;
    }
    HGDIOBJ oldBitmap = SelectObject(hdcMem, hBitmap);

    ID2D1DCRenderTarget* target = nullptr;
    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    bool ok = false;
    if (SUCCEEDED(d2dFactory->CreateDCRenderTarget(&props, &target)) && target)
    {
        RECT rc = { 0, 0, width, height };
        if (SUCCEEDED(target->BindDC(hdcMem, &rc)))
        {
            target->BeginDraw();
            target->Clear(D2D1::ColorF(0, 0, 0, 0));
            // 第1段階の動作表示バッジ (左上)。BML描画本体は次段階。
            ID2D1SolidColorBrush* brush = nullptr;
            if (SUCCEEDED(target->CreateSolidColorBrush(
                    D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.55f), &brush)) && brush)
            {
                target->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(8, 8, 360, 44), 6, 6), brush);
                brush->Release();
            }
            IDWriteTextFormat* format = nullptr;
            if (SUCCEEDED(dwriteFactory->CreateTextFormat(
                    L"Yu Gothic UI", nullptr,
                    DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                    DWRITE_FONT_STRETCH_NORMAL, 16.0f, L"ja-jp", &format)) && format)
            {
                ID2D1SolidColorBrush* textBrush = nullptr;
                if (SUCCEEDED(target->CreateSolidColorBrush(
                        D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &textBrush)) && textBrush)
                {
                    const wchar_t* text = L"BML native renderer (stage 1)";
                    target->DrawTextW(text, static_cast<UINT32>(wcslen(text)), format,
                        D2D1::RectF(20, 15, 352, 40), textBrush);
                    textBrush->Release();
                }
                format->Release();
            }
            ok = SUCCEEDED(target->EndDraw());
        }
        target->Release();
    }
    if (ok)
    {
        POINT src = { 0, 0 };
        SIZE size = { width, height };
        BLENDFUNCTION blend = {};
        blend.BlendOp = AC_SRC_OVER;
        blend.SourceConstantAlpha = 255;
        blend.AlphaFormat = AC_SRC_ALPHA;
        ok = UpdateLayeredWindow(hOverlay, hdcScreen, nullptr, &size,
            hdcMem, &src, 0, &blend, ULW_ALPHA) != FALSE;
    }
    SelectObject(hdcMem, oldBitmap);
    DeleteObject(hBitmap);
    DeleteDC(hdcMem);
    ReleaseDC(nullptr, hdcScreen);
    return ok;
}

void BmlNativeRenderer::Resize()
{
    if (!active || !hParent || !hOverlay || !IsWindow(hParent))
    {
        return;
    }
    RECT rect = {};
    if (!GetClientRect(hParent, &rect))
    {
        return;
    }
    int width = rect.right - rect.left;
    int height = rect.bottom - rect.top;
    if (width <= 0 || height <= 0 || (width == lastWidth && height == lastHeight))
    {
        return;
    }
    lastWidth = width;
    lastHeight = height;
    SetWindowPos(hOverlay, HWND_TOP, 0, 0, width, height,
        SWP_NOACTIVATE | SWP_SHOWWINDOW);
    RenderBadge();
}

void BmlNativeRenderer::Shutdown()
{
    active = false;
    if (hOverlay)
    {
        DestroyWindow(hOverlay);
        hOverlay = nullptr;
    }
    hParent = nullptr;
    if (dwriteFactory)
    {
        dwriteFactory->Release();
        dwriteFactory = nullptr;
    }
    if (d2dFactory)
    {
        d2dFactory->Release();
        d2dFactory = nullptr;
    }
    if (jsContext)
    {
        JS_FreeContext(jsContext);
        jsContext = nullptr;
    }
    if (jsRuntime)
    {
        JS_FreeRuntime(jsRuntime);
        jsRuntime = nullptr;
    }
}

LRESULT CALLBACK BmlNativeRenderer::OverlayWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    // 入力はWS_EX_TRANSPARENTで素通り。描画はUpdateLayeredWindow側。
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}
