#include "pch.h"

#define TVTEST_PLUGIN_CLASS_IMPLEMENT
#include "thirdparty/TVTestPlugin.h"
#include "resource.h"
#include <queue>
#include <optional>
#include <wil/stl.h>
#include <wil/win32_helpers.h>
#include "NVRAMSettingsDialog.h"
#include "proxy.h"
#include "InputDialog.h"
#include "OneSeg.h"
#include "EdcbCore.h"
#include "BmlNativeRenderer.h"
#include <shellapi.h>
#include <psapi.h>
#include <map>
#include <set>
#include <functional>
#include <chrono>
#include <sstream>
#include <algorithm>
#include <winscard.h>
#include <thread>
#include <condition_variable>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <fstream>
#include <cctype>
#include <cstddef>
#include <cstring>
#include <objbase.h>

// リモコンダイアログのコントロールID (1000-1051) と重ならないコマンド専用ID。
// resource.hは変更しないため、ここで定義する (TVTestコマンドとして登録する)。
#define IDC_KEY_VCR_PLAY 1100
#define IDC_KEY_VCR_PAUSE 1101
#define IDC_KEY_VCR_PLAY_PAUSE 1102
#define IDC_KEY_VCR_STOP 1103
#define IDC_KEY_VCR_FAST_FWD 1104
#define IDC_KEY_VCR_REWIND 1105
#define IDC_KEY_VCR_TRACK_NEXT 1106
#define IDC_KEY_VCR_TRACK_PREV 1107
#define IDC_STOP_HTML5 1108
#define IDC_SHOW_CHANNEL_BANNER 1109
#define IDC_SHOW_RECOMMENDATIONS 1110
#define IDC_SHOW_VIEWING_HISTORY 1111
#define IDC_SHOW_RESERVATIONS 1112
#define IDC_SHOW_RECORDINGS 1113
#define IDC_SHOW_CS_BOARD 1114
// 番組表コマンド／メニュー用ID (プラグインコマンドIDとは別空間)
#define ID_PROGRAMGUIDE_DATA_INFO 1
#define ID_PROGRAMGUIDE_MENU_DATA_INFO 1
#define ID_PROGRAMGUIDE_MENU_TUNE_DATA 2
#pragma comment(lib, "winscard.lib")
#pragma comment(lib, "ws2_32.lib")

using namespace Microsoft::WRL;

// #pragma comment(lib, "ntdll.lib")
// extern "C" ULONG DbgPrint(PCSTR Format, ...);

// メッセージウィンドウ向けメッセージ
#define WM_APP_PACKET (WM_APP + 0)
#define WM_APP_RESIZE (WM_APP + 1)
#define WM_APP_RESPONSE (WM_APP + 2)
#define WM_APP_INPUT (WM_APP + 3)
#define WM_APP_ENABLE_PLUGIN (WM_APP + 4)
#define WM_APP_DB4K (WM_APP + 5)
#define WM_APP_IRDID (WM_APP + 6)
#define WM_APP_COMPANION (WM_APP + 7)
#define WM_APP_SDTT (WM_APP + 8)
#define WM_APP_NOTICE (WM_APP + 9)

// サイドパネル向けメッセージ
#define WM_APP_ON_PANEL_COLOR_CHANGE (WM_APP + 0)
#define WM_APP_ON_PANEL_SIZE (WM_APP + 1)

struct DeferralResponse
{
    wil::com_ptr<ICoreWebView2Deferral> deferral;
    wil::com_ptr<ICoreWebView2WebResourceRequestedEventArgs> args;
    DWORD statusCode = 0;
    std::wstring statusCodeText;
    std::wstring headers;
    std::vector<BYTE> content;
};

#define IDT_SHOW_EVR_WINDOW 1
#define IDT_RESIZE 2

struct UsedKey
{
    bool basic = false;
    bool dataButton = false;
    bool numericTuning = false;
    bool special1 = false;
    bool special2 = false;
};

struct Status
{
    std::wstring url;
    bool receiving = false;
    bool loading = false;
    // HTML5アプリケーション (Hybridcast/BS4K) の文書を表示中かどうか
    bool html5 = false;
};

struct PacketQueue
{
private:
    std::mutex queueMutex;
    std::vector<BYTE> currentBlock;
    std::queue<std::vector<BYTE>> queue;
    // 消費済みブロックの再利用プール (100msごとの94KB確保を避ける)
    std::vector<std::vector<BYTE>> recycled;
    std::atomic<bool> invalidate{ false };
    // WebView読み込み完了まではパケットを溜めない (溜めても捨てるだけ)。
    // 24時間運用でデータ放送非表示時のコピーをほぼゼロにする。
    std::atomic<bool> accepting{ false };
    // 除外PIDはスナップショットをatomicで差し替え、TSスレッド側は
    // パケットごとにmutexを取らない。
    std::atomic<std::shared_ptr<const std::unordered_set<WORD>>> pidsToExclude{
        std::make_shared<const std::unordered_set<WORD>>() };
    std::unordered_map<WORD, int> pcrPIDCandidates;
    int pcrPID = -1;
    DWORD pcr = 0;
    DWORD lastBlockPCR = 0;
public:
    static constexpr size_t packetSize = 188;
    static constexpr size_t packetBlockSize = packetSize * 500;
    static constexpr size_t maxQueueLength = 100;

    PacketQueue()
    {
        currentBlock.reserve(packetBlockSize);
    }

    // TSスレッドでのみ呼び出せる
    bool enqueuePacket(BYTE* packet)
    {
        if (this->invalidate.exchange(false))
        {
            this->currentBlock.clear();
        }
        // 8-bit sync byte
        // 1-bit TEI
        // 1-bit PUSI
        // 1-bit priority
        // 13-bit PID
        bool transportErrorIndicator = !!(packet[1] & 0x80);
        WORD pid = ((packet[1] << 8) | packet[2]) & 0x1fff;
        int adaptationFieldControl = (packet[3] >> 4) & 0x03;
        bool pcrFlag = false;
        if (!transportErrorIndicator && !!(adaptationFieldControl & 2))
        {
            int adaptationLength = packet[4];
            pcrFlag = !!(packet[5] & 0x10);
            if (adaptationLength >= 6 && pcrFlag)
            {
                // 参照するPCRのPIDを適当に選ぶ
                if (pid != this->pcrPID)
                {
                    auto it = this->pcrPIDCandidates.find(pid);
                    if (it == this->pcrPIDCandidates.end())
                    {
                        it = this->pcrPIDCandidates.emplace(pid, 0).first;
                    }
                    // 最初に3回出現するか、参照済みPCRが現れずに5回出現したPCRを使う
                    it->second++;
                    if ((this->pcrPID < 0 && it->second >= 3) || it->second >= 5)
                    {
                        this->pcrPID = pid;
                    }
                }
                if (pid == this->pcrPID)
                {
                    // PCRを取得する。時計演算の便利のため下位1bitは捨てる
                    this->pcrPIDCandidates.clear();
                    this->pcr = (static_cast<DWORD>(packet[6]) << 24) | (packet[7] << 16) | (packet[8] << 8) | packet[9];
                }
            }
        }

        auto excludeSnapshot = this->pidsToExclude.load(std::memory_order_relaxed);
        bool acceptPacket = !excludeSnapshot || excludeSnapshot->count(pid) == 0;
        if (acceptPacket)
        {
            this->currentBlock.insert(this->currentBlock.end(), packet, packet + this->packetSize);
        }
        else if (pcrFlag)
        {
            // 除外されているPIDにPCRが含まれていればPCRのみをキューに加える
            BYTE pcr_packet[packetSize] = {};
            pcr_packet[0] = 0x47;
            // adaptation_field_control=0b10なのでCIは加算されない、0固定で間に合わせる
            pcr_packet[1] = pid >> 8;
            pcr_packet[2] = pid & 0xff;
            pcr_packet[3] = 2 << 4;
            pcr_packet[4] = packetSize - 5; // adaptation_field_length
            pcr_packet[5] = 0x10; // PCR
            memcpy(pcr_packet + 6, packet + 6, 6);
            memset(pcr_packet + 12, 0xff, sizeof(pcr_packet) - 12);
            this->currentBlock.insert(this->currentBlock.end(), pcr_packet, pcr_packet + sizeof(pcr_packet));
        }

        // PCRが100ミリ秒以上進めばキューに加える
        // キューには100*maxQueueLengthミリ秒分ほど貯められる
        if (this->currentBlock.size() >= this->packetBlockSize ||
            (!this->currentBlock.empty() && (this->pcr - this->lastBlockPCR) >= 45 * 100))
        {
            {
                std::lock_guard<std::mutex> lock(this->queueMutex);
                this->queue.push(std::move(this->currentBlock));
                if (this->queue.size() > this->maxQueueLength)
                {
                    // 古いものを中身再利用して捨てる
                    this->currentBlock.swap(this->queue.front());
                    this->queue.pop();
                }
            }
            this->currentBlock.clear();
            if (this->currentBlock.capacity() < this->packetBlockSize)
            {
                std::lock_guard<std::mutex> lock(this->queueMutex);
                if (!this->recycled.empty())
                {
                    this->currentBlock.swap(this->recycled.back());
                    this->recycled.pop_back();
                    this->currentBlock.clear();
                }
            }
            if (this->currentBlock.capacity() < this->packetBlockSize)
            {
                this->currentBlock.reserve(this->packetBlockSize);
            }
            this->lastBlockPCR = this->pcr;
            return true;
        }
        return false;
    }

    // どのスレッドからも呼び出せる
    void clear()
    {
        std::lock_guard<std::mutex> lock(this->queueMutex);
        std::queue<std::vector<BYTE>>().swap(this->queue);
        this->invalidate = true;
    }

    // どのスレッドからも呼び出せる
    std::optional<std::vector<BYTE>> pop()
    {
        std::lock_guard<std::mutex> lock(this->queueMutex);
        if (this->queue.empty())
        {
            return std::nullopt;
        }
        auto r = std::move(this->queue.front());
        this->queue.pop();
        return r;
    }

    // どのスレッドからも呼び出せる
    void setPIDsToExclude(std::unordered_set<WORD> pids)
    {
        this->pidsToExclude.store(
            std::make_shared<const std::unordered_set<WORD>>(std::move(pids)),
            std::memory_order_relaxed);
    }

    void setAccepting(bool value)
    {
        this->accepting.store(value, std::memory_order_relaxed);
        if (!value)
        {
            this->clear();
        }
    }

    bool isAccepting() const
    {
        return this->accepting.load(std::memory_order_relaxed);
    }

    // 消費済みブロックを再利用プールへ戻す (上限4個)
    void recycle(std::vector<BYTE>&& block)
    {
        if (block.capacity() < packetBlockSize)
        {
            return;
        }
        block.clear();
        std::lock_guard<std::mutex> lock(this->queueMutex);
        if (this->recycled.size() < 4)
        {
            this->recycled.push_back(std::move(block));
        }
    }
};

struct Audio
{
    std::optional<BYTE> componentId;
    std::optional<int> index;
    std::optional<TVTest::DualMonoChannel> dualMonoChannel;

    Audio()
    {
    }

    Audio(BYTE componentId, TVTest::DualMonoChannel dualMonoChannel)
    {
        this->componentId = componentId;
        if (dualMonoChannel != TVTest::DUAL_MONO_CHANNEL_INVALID)
        {
            this->dualMonoChannel = dualMonoChannel;
        }
    }

    Audio(int index)
    {
        if (index != -1)
        {
            this->index = index;
        }
    }

    std::optional<int> getChannelId()
    {
        if (this->dualMonoChannel.has_value())
        {
            switch (this->dualMonoChannel.value())
            {
                // 第一チャンネル
            case TVTest::DUAL_MONO_CHANNEL_MAIN:
                return 1;
                // 第二チャンネル
            case TVTest::DUAL_MONO_CHANNEL_SUB:
                return 2;
                // 両方
            case TVTest::DUAL_MONO_CHANNEL_BOTH:
                return 3;
            }
        }
        return std::nullopt;
    }

    void setChannelId(int channelId)
    {
        switch (channelId)
        {
            // 第一チャンネル
        case 1:
            this->dualMonoChannel = TVTest::DUAL_MONO_CHANNEL_MAIN;
            break;
            // 第二チャンネル
        case 2:
            this->dualMonoChannel = TVTest::DUAL_MONO_CHANNEL_SUB;
            break;
            // 両方
        case 3:
            this->dualMonoChannel = TVTest::DUAL_MONO_CHANNEL_BOTH;
            break;
        default:
            this->dualMonoChannel = std::nullopt;
            break;
        }
    }
};

// Plugins/TVTDataBroadcastingHybrid.tvtp
std::wstring utf8StrToWString(const char* s);

// Html5Debug時のみ注入するJSコンソール/未捕捉例外の捕捉。
// {type:"diagLog",text:...} をnativeへ送り、debug.logへ記録させる。
static const wchar_t* DiagConsoleCaptureScript()
{
    return LR"JS(
(() => {
  if (window.__diagCaptureInstalled) return;
  window.__diagCaptureInstalled = true;
  const send = (level, args) => {
    try {
      const text = Array.from(args).map(a => {
        try { return typeof a === "string" ? a : JSON.stringify(a); }
        catch { return String(a); }
      }).join(" ").slice(0, 1000);
      window.chrome?.webview?.postMessage({ type: "diagLog", text: level + ": " + text });
    } catch {}
  };
  for (const level of ["log", "info", "warn", "error"]) {
    const orig = console[level]?.bind(console);
    if (orig) console[level] = (...args) => { send(level, args); orig(...args); };
  }
  window.addEventListener("error", e => send("window.onerror", [e.message, e.filename, e.lineno]));
  window.addEventListener("unhandledrejection", e => send("unhandledrejection", [String(e.reason)]));
})();
)JS";
}

class CDataBroadcastingWV2 : public TVTest::CTVTestPlugin, TVTest::CTVTestEventHandler
{
    // Plugins/TVTDataBroadcastingHybrid.ini
    std::wstring iniFile;
    // Plugins/TVTDataBroadcastingHybrid/
    std::wstring baseDirectory;
    // Plugins/TVTDataBroadcastingHybrid/resources/
    std::wstring resourceDirectory;
    // Plugins/TVTDataBroadcastingHybrid/WebView2Data/
    std::wstring webView2DataDirectory;
    // Plugins/TVTDataBroadcastingHybrid/WebView2/
    std::wstring webView2Directory;

    std::atomic<bool> webViewLoaded{ false };
    PacketQueue packetQueue;
    std::vector<WCHAR> packetsToJsonBuf;

    HWND hRemoteWnd = nullptr;
    HWND hPanelWnd = nullptr;
    HWND hVideoWnd = nullptr;
    HWND hWebViewWnd = nullptr;
    HWND hViewWnd = nullptr;
    HWND hContainerWnd = nullptr;
    HWND hMessageWnd = nullptr;
    HWND hOneSegWnd = nullptr;
    HBRUSH hbrPanelBack = nullptr;
    HBRUSH hbrBRGYBacks[4] = {};
    HFONT hPanelFont = nullptr;
    // WM_INITDIALOGで実DPIに更新される。未設定のまま割らないよう96を既定にする
    UINT panelInitialDpi = 96;
    std::vector<std::pair<HWND, RECT>> panelItems;
    wil::com_ptr<IBasicVideo> basicVideo;
    // MPC Video Rendererなどレンダラのフィルタ自身のIBasicVideoを遅延して探すため
    wil::com_ptr<IGraphBuilder> graphBuilder;
    bool basicVideoProbed = false;
    // SetWindowPosで動画ウィンドウを動かしたかどうか (戻す必要がある)
    bool videoWndMoved = false;
    bool ProbeRendererBasicVideo();
    // Html5Debugのキャッシュ。ini読み取りはタイマー (10秒ごと) と
    // 有効化時にだけ行い、ログ呼び出しごとにファイルへ触らない。
    std::atomic<bool> html5DebugCached{ false };
    bool Html5DebugEnabled()
    {
        return this->html5DebugCached.load(std::memory_order_relaxed);
    }
    void RefreshHtml5DebugCache()
    {
        bool enabled = this->GetIniItem(L"Html5Debug", 0) != 0;
        this->html5DebugCached.store(enabled, std::memory_order_relaxed);
        this->rootCertDiagEnabled.store(enabled, std::memory_order_relaxed);
        this->RefreshBmlSaveCache();
    }
    // Html5Debug=1のときだけdebug.logへ1行記録する (日時付き)。
    // 個人情報 (カードID・クエリ文字列等) は呼び出し側で除去すること。
    void Html5DebugLog(const wchar_t* text)
    {
        if (!this->Html5DebugEnabled())
        {
            return;
        }
        static std::mutex logMutex;
        std::lock_guard<std::mutex> lock(logMutex);
        // ローテーション: 8MBを超えたらdebug.log.1へ1世代だけ退避。
        // サイズ確認は512行に1回だけ (毎行statしない)。
        static int linesSinceSizeCheck = 0;
        auto logPath = std::filesystem::path(this->baseDirectory) / L"debug.log";
        if (++linesSinceSizeCheck >= 512)
        {
            linesSinceSizeCheck = 0;
            std::error_code ec;
            auto size = std::filesystem::file_size(logPath, ec);
            if (!ec && size > 8 * 1024 * 1024)
            {
                auto rotated = logPath;
                rotated += L".1";
                std::filesystem::remove(rotated, ec);
                ec.clear();
                std::filesystem::rename(logPath, rotated, ec);
            }
        }
        FILE* f = nullptr;
        if (!_wfopen_s(&f, logPath.c_str(), L"a, ccs=UTF-8") && f)
        {
            SYSTEMTIME st = {};
            GetLocalTime(&st);
            fwprintf(f, L"%04d-%02d-%02d %02d:%02d:%02d.%03d %s\n",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, text);
            fclose(f);
        }
    }
    void DiagLog(const wchar_t* category, const std::wstring& text)
    {
        if (!this->Html5DebugEnabled())
        {
            return;
        }
        std::wstring line = L"[";
        line += category;
        line += L"] ";
        // 改行を潰して1イベント1行に保つ
        for (auto c : text)
        {
            line += (c == L'\r' || c == L'\n') ? L' ' : c;
            if (line.size() > 2048)
            {
                line += L"...";
                break;
            }
        }
        this->Html5DebugLog(line.c_str());
    }
    // URLはクエリ・フラグメントを落として記録する (個人情報混入防止)
    static std::wstring DiagStripUrl(const std::wstring& url)
    {
        auto pos = url.find_first_of(L"?#");
        return pos == std::wstring::npos ? url : url.substr(0, pos);
    }
    static std::wstring DiagStripUrlUtf8(const std::string& url)
    {
        auto pos = url.find_first_of("?#");
        return utf8StrToWString((pos == std::string::npos ? url : url.substr(0, pos)).c_str());
    }
    wil::com_ptr<IBaseFilter> vmr7Renderer;
    wil::com_ptr<IBaseFilter> vmr9Renderer;
    bool invisible = false;
    RECT videoRect = {};
    RECT containerRect = {};
    TVTest::ServiceInfo currentService = {};
    bool currentServiceIsOneSeg = false;
    TVTest::ChannelInfo currentChannel = {};
    Status status;
    bool deferWebView = false;
    // BML自前レンダラー第1段階基盤 (ini BmlRenderer=native時のみ生成)
    std::unique_ptr<BmlNativeRenderer> bmlNativeRenderer;
    const int MAX_VOLUME = 100;
    int currentVolume = MAX_VOLUME;
    bool useTVTestVolume = true;
    bool useTVTestChannelCommand = true;
    UsedKey usedKey{};
    // iniのEnableNetworkが1であればProxySessionが初期化されenableNetworkもtrueになる
    // ただしenableNetworkの方は実行時にボタンで切り替えられる
    std::unique_ptr<ProxySession> proxySession;
    bool enableNetwork = true;
    std::unique_ptr<InputDialog> inputDialog;
    Audio mainAudio;
    bool isPlayingMainAudio = true;
    std::unique_ptr<OneSegWindow> oneSegWindow;
    bool oneSegWindowIsShown = false;
    virtual bool OnChannelChange();
    virtual bool OnServiceChange();
    virtual bool OnServiceUpdate();
    virtual bool OnCommand(int ID);
    virtual bool OnPluginEnable(bool fEnable);
    virtual void OnFilterGraphInitialized(TVTest::FilterGraphInfo* pInfo);
    virtual void OnFilterGraphFinalize(TVTest::FilterGraphInfo* pInfo);
    virtual bool OnStatusItemDraw(TVTest::StatusItemDrawInfo* pInfo);
    virtual bool OnFullscreenChange(bool fFullscreen);
    virtual bool OnPluginSettings(HWND hwndOwner);
    virtual bool OnColorChange();
    virtual bool OnPanelItemNotify(TVTest::PanelItemEventInfo* pInfo);
    virtual bool OnProgramGuideCommand(UINT Command, const TVTest::ProgramGuideCommandParam* pParam);
    virtual int OnProgramGuideProgramInitializeMenu(const TVTest::ProgramGuideProgramInfo* pProgramInfo, const TVTest::ProgramGuideProgramInitializeMenuInfo* pInfo);
    virtual bool OnProgramGuideProgramMenuSelected(const TVTest::ProgramGuideProgramInfo* pProgramInfo, UINT Command);
    virtual bool OnVolumeChange(int Volume, bool fMute);
    virtual bool OnAudioStreamChange(int Stream);
    virtual bool OnStereoModeChange(int StereoMode);
    virtual void OnAudioFormatChange();
    virtual void OnDarkModeChanged(bool fDarkMode);

    HWND GetFullscreenWindow();
    void RestoreVideoWindow();
    void ResizeVideoWindow();
    void Tune();
    void InitWebView2();
    bool caption = false;
    void SetCaptionState(bool enable);
    void UpdateCaptionState(bool showIndicator);
    void UpdateVolume();
    std::wstring GetIniItem(const wchar_t* key, const wchar_t* def);
    INT GetIniItem(const wchar_t* key, INT def);
    bool SetIniItem(const wchar_t* key, const wchar_t* data);
    void Disable(bool finalize);
    void EnablePanelButtons(bool enable);
    HRESULT Proxy(ICoreWebView2WebResourceRequestedEventArgs* args, LPCWSTR proxyUrl);
    void UpdateNetworkToggleButton(HWND hWnd);
    void SetNetworkState(bool enable);
    void UpdateNetworkState();
    void UpdateAudioStream();
    void RestoreMainAudio();
    void SelectAudio(Audio audio);
    Audio GetSelectedAudio();
    void ShowRemoteControlDialog();
    void CreateMessageWindow();
    void CreateOneSegWindow();
    void DestroyOneSegWindow();
    void UpdateDigitButton();
    void SetPanelFont();

    wil::com_ptr<ICoreWebView2Controller> webViewController;
    wil::com_ptr<ICoreWebView2> webView;
    wil::com_ptr<ICoreWebView2Environment> webViewEnvironment;

    // ARIB-HTML5 (Hybridcast/BS4K) アプリケーションエンジン
    wil::com_ptr<ICoreWebView2Controller> html5Controller;
    wil::com_ptr<ICoreWebView2> html5WebView;
    HWND hHtml5WebViewWnd = nullptr;
    bool html5Enabled = false;
    bool html5Active = false;
    bool html5Creating = false;
    bool html5Unmanaged = false;
    bool html5Layered = false;
    nlohmann::json html5Launch;
    std::wstring html5ScriptId;
    std::string html5RuntimeScript;
    int html5DocWidth = 1920;
    int html5DocHeight = 1080;
    RECT html5Bounds = {};
    struct
    {
        bool red = true, green = true, yellow = true, blue = true, navigation = true, numeric = false, vcr = false, dbutton = true;
    } html5KeySet;
    // BML側の映像位置 (HTML5エンジン終了時に戻す)
    RECT bmlVideoRect = {};
    bool bmlInvisible = false;
    std::map<std::string, std::string> html5Storage;
    bool html5StorageLoaded = false;
    // --- 監査指摘対応で追加した状態・ヘルパー (既存シグネチャ・RPC名・ini名は不変) ---
    // HTML5生成・遷移の世代トークン。生成中停止・サービス切替・無効化で進め、
    // 古い世代のコールバックが後から表示を復活させないようにする。
    // Html5Engine.inl側はCreateHtml5WebView/NavigateHtml5で捕捉・照合すること。
    uint64_t html5Generation = 0;
    bool html5StopRequested = false;
    // 手動終了したアプリケーションのキー (profile|organizationId|applicationId|url)。
    // 同一キーのAUTOSTART再起動だけを抑止し、URL変更・サービス切替・明示起動で解除する。
    std::string html5ManualStopKey;
    // BML側から通知される字幕存在フラグ (未通知の間はfalse)。
    bool captionExistent = false;
    // 実カードから読み取ったCA_system_id (-1: 未取得)。識別子のみで鍵・復号には触れない。
    std::atomic<int> caSystemId{ -1 };
    // ストレージ領域の明示分離。証明書領域はキー名の文字列では判定せず、
    // 呼び出し側が明示した領域 (または旧certファイル由来) でのみ決まる。
    enum class Html5StorageArea { Common = 0, Local = 1, Cert = 2, Volatile = 3 };
    std::map<std::string, Html5StorageArea> html5StorageAreas;
    // greg/uregの正本 (不揮発化しない)。BML側・ランタイム側のキャッシュは
    // ここへ委譲するのが単一正本化の前提 (TS/inl側の連携変更が必要)。
    std::map<std::string, std::string> html5Greg;
    // WebView2プロファイルは使用中削除できないため、無効化時に削除する予約。
    bool pendingWebView2ProfileDelete = false;
    std::string companionUdn;
    std::string db4kLastStatus;
    bool db4kAbiChecked = false;
    std::string db4kAbiReport;
    uint64_t BumpHtml5Generation();
    bool IsCurrentHtml5Generation(uint64_t generation) const;
    static std::string Html5LaunchKey(const nlohmann::json& launch);
    void MarkHtml5ManuallyStopped();
    bool IsHtml5AutoStartSuppressed(const nlohmann::json& launch) const;
    void ClearHtml5AutoStartSuppression();
    bool IsHtml5KeyRefused(const std::string& name);
    int GetHtml5EventMask();
    int GetCASystemId() const;
    bool ValidateHtml5KeyCodeOverride(const std::string& name, int value) const;
    // 平文JSON等の書き込みをtemp+renameでアトミック化する。
    bool WriteTextFileAtomically(const std::filesystem::path& path, const std::string& content, std::wstring* error = nullptr);
    // 破損ファイルを黙って捨てず、時刻付き名前に退避する。
    bool BackupCorruptFile(const std::filesystem::path& path, std::wstring* backupPath = nullptr);
    // JSON読み込み。破損時は退避してログに残し、falseを返す (existedで不在と区別)。
    bool ReadJsonFileWithCorruptBackup(const std::filesystem::path& path, nlohmann::json& out, bool& existed);
    Html5StorageArea ClassifyHtml5StorageKey(const std::string& key, const std::string& explicitArea) const;
    void SetHtml5StorageEntry(const std::string& key, const std::string& value, Html5StorageArea area);
    bool RemoveHtml5StorageEntry(const std::string& key);
    std::optional<std::string> GetHtml5StorageEntry(const std::string& key) const;
    // 「すべて削除」: HTML5ストレージ・予約・Greg・UDNを即時削除し、
    // WebView2プロファイルは無効化時削除を予約する。結果をreportに明示する。
    bool DeleteAllSavedData(std::wstring& report);
    // DRCS (外字グリフ) キャッシュの保存先ディレクトリを確保する。
    // 現状ネイティブ側へ実グリフが供給される経路は無い (字幕描画は
    // ブラウザ側) ため、保存先の確保と「すべて削除」対象化までを行う。
    std::filesystem::path EnsureDrcsCacheDirectory();
    // キュー溢れを呼び出し側へ返す版 (既存QueueCompanionMessageは互換のため残す)。
    bool TryQueueCompanionMessage(const nlohmann::json& message);
    std::string GetOrCreateCompanionUdn();
    std::string ResolveCompanionAdvertiseAddress(const std::string& bindAddress, const std::string& configured) const;
    bool ValidateCompanionMessage(const nlohmann::json& message, std::string& error) const;
    static bool IsCompanionLoopbackAddress(const std::string& address);
    int GetDB4KPendingTimeoutMs();
    bool CheckDB4KModuleAbi(HMODULE module, std::string& report);
    std::optional<std::string> ChooseUniqueDB4KFile(const std::string& fileList, const std::string& requestedPath) const;
    void SetDB4KStatus(const std::string& status);
    std::string GetDB4KStatus() const;
    bool ValidateReservationForStorage(const nlohmann::json& reservation, std::string& error) const;
    nlohmann::json FindReservationConflicts(const nlohmann::json& list) const;
    static bool IsSeriesReservation(const nlohmann::json& reservation);
    static std::optional<long long> ReservationTimeMillis(const nlohmann::json& reservation, const char* key);
    void InitHtml5();
    void SendHtml5Config();
    // 挿入中のB-CASカードからカードIDを読み取る (STD-B24 getIRDID(5)用)
    // カードIDは別スレッドで読み取る (スマートカードI/OはUIスレッドをブロックしうるため)
    std::string cardId;
    std::mutex cardIdMutex;
    std::atomic<bool> cardIdStarted{ false };
    std::atomic<bool> cardIdPolling{ false };
    std::thread cardIdThread;
    std::string ReadBCASCardID();
    void StartReadCardIdAsync();
    void PostIRDID();
    void SendIRDID();
    // ステータスバーに表示するHTML5文書を設定する
    void SetHtml5Status(LPCWSTR uri, bool loading);
    void LaunchHtml5(const nlohmann::json& launch);
    void CreateHtml5WebView();
    void NavigateHtml5();
    void StopHtml5(bool reloadBML);
    void UpdateHtml5Bounds();
    void OnHtml5WebMessage(const nlohmann::json& message);
    HRESULT OnHtml5WebResourceRequested(ICoreWebView2WebResourceRequestedEventArgs* args);
    void PostToHtml5(const nlohmann::json& message);
    bool OnHtml5Command(int ID);
    std::string BuildHtml5ConfigScript();
    void TuneToService(int originalNetworkId, int transportStreamId, int serviceId);
    nlohmann::json HandleHtml5NativeRPC(const std::string& method, const nlohmann::json& params, bool& handled);
    void LoadHtml5Storage();
    void SaveHtml5Storage();
    // 視聴・録画予約
    nlohmann::json reservations = nlohmann::json::array();
    bool reservationsLoaded = false;
    std::mutex reservationsMutex;
    void LoadReservations();
    void SaveReservations();
    void ReplaceReservations(const nlohmann::json& value);
    void CheckReservations();
    // 録画予約の渡し先。既定はEDCB (チューナー管理・録画実行はEDCB側)。
    // RecordingBackend=internal の明示時だけ従来のTVTest録画を使う。
    bool RecordingBackendIsEdcb();
    bool EdcbFallbackToInternal();
    // 未送信の録画予約をEDCBへ渡す (別スレッド、UIを止めない)。
    // シリーズ予約は次回放送が確定 (開始時刻が入る) するたびに渡す。
    void DispatchRecordReservationsToEdcb();
    std::atomic<bool> edcbDispatchRunning{ false };
    std::thread edcbDispatchThread;
    // 既存予約の開始・長さをEPGの変更 (延長・繰り下げ等) に追随させる。
    // 新規の自動予約はしない。時刻指定予約 (timed) は対象外。
    void FollowReservationChanges();
    ULONGLONG lastReservationFollowTick = 0;
    std::wstring BuildUserAgent(const std::string& profile, const std::wstring& baseUserAgent);
    // iniの受信機設定 (フォント割当・字幕言語/主副・音声ガイド・
    // アクセシビリティ・EPG用User-Agent) をWebView向けconfig JSONにする。
    nlohmann::json ReceiverSettingsJson();
    // CaptionAudioModeがiniに明示されている場合だけ、現在番組の音声構成に
    // 応じて主/副音声の選択を試みる (番組ごとに一度だけ)。
    void ApplyCaptionAudioMode();
    std::string captionAudioAppliedKey;
    // SDTT (ソフトウェアダウンロードトリガ) 更新通知。
    // ストリームコールバック (TSスレッド) から触るためatomicで持つ。
    std::atomic<bool> sdttNoticeEnabled{ true };
    std::atomic<uint64_t> lastSdttSectionKey{ 0 };
    std::atomic<ULONGLONG> lastSdttNoticeTick{ 0 };
    // ルート証明書記述子 (DSM-CC DII内 descriptor_tag=0xCA) の診断。
    // Html5Debug=1のときだけTSスレッドでDIIセクション (table_id 0x3B)
    // をPIDごとに再構成し、debug.logへ記録する。証明書本体らしき長い
    // データは長さと先頭64バイトまでしか出さない。無効時はatomicの
    // 読み取り1回だけで素通りする。再構成状態はmutexで守る
    // (クリアはUIスレッド、更新はTSスレッド)。
    std::atomic<bool> rootCertDiagEnabled{ false };
    struct RootCertDiagPartial
    {
        std::vector<BYTE> data;
        size_t expected = 0; // セクション全体の長さ (3+section_length)。未確定は0
        int lastContinuity = -1;
    };
    std::mutex rootCertDiagMutex;
    std::unordered_map<WORD, RootCertDiagPartial> rootCertDiagPartials;
    std::unordered_set<uint64_t> rootCertDiagSeen;
    void RootCertDiagPacket(BYTE* packet);
    // 以下2つはrootCertDiagMutex保持中に呼ぶこと。ログ行はlinesへ溜め、
    // 呼び出し側がロック解放後に書き出す (TSスレッドを止めないため)。
    void RootCertDiagAppend(WORD pid, const BYTE* data, size_t size, bool mayStartNew,
        std::vector<std::wstring>& lines);
    void RootCertDiagSection(WORD pid, const std::vector<BYTE>& section,
        std::vector<std::wstring>& lines);
    void ResetRootCertDiagState();
    // BMLファイル保存 (ini SaveBmlFiles=1のときだけ)。DSM-CC
    // データカルーセルのDII (0x3B) / DDB (0x3C) をTSスレッドで
    // 再構成し、完成モジュールをワーカースレッドでファイルへ書く。
    // 無効時はatomicの読み取り1回だけで素通りする。
    std::atomic<bool> bmlSaveEnabled{ false };
    struct BmlSaveJob
    {
        std::wstring service;
        WORD pid = 0;
        uint32_t downloadId = 0;
        uint16_t moduleId = 0;
        int version = 0;
        std::wstring name;
        std::vector<BYTE> data;
    };
    struct BmlModuleInfo
    {
        uint32_t size = 0;
        int version = 0;
        uint16_t blockSize = 0;
        std::wstring name;
    };
    struct BmlModulePartial
    {
        std::map<uint16_t, std::vector<BYTE>> blocks;
        size_t bytes = 0;
    };
    std::mutex bmlSaveStateMutex;
    std::unordered_map<WORD, RootCertDiagPartial> bmlSavePartials;
    std::map<uint64_t, BmlModuleInfo> bmlModuleInfos;
    std::map<uint64_t, BmlModulePartial> bmlModulePartials;
    size_t bmlModulePartialBytes = 0;
    std::unordered_set<uint64_t> bmlSaveSeenHashes;
    std::wstring bmlSaveServiceName;
    std::mutex bmlSaveQueueMutex;
    std::condition_variable bmlSaveCv;
    std::queue<BmlSaveJob> bmlSaveQueue;
    bool bmlSaveStop = false;
    std::thread bmlSaveThread;
    std::wstring bmlSaveDirectory;
    int bmlSaveMaxFiles = 2000;
    int bmlSaveMaxTotalMB = 256;
    void RefreshBmlSaveCache();
    void BmlSavePacket(BYTE* packet);
    void BmlSaveAppend(WORD pid, const BYTE* data, size_t size, bool mayStartNew);
    void BmlSaveSection(WORD pid, const std::vector<BYTE>& section);
    void BmlSaveTryComplete(uint64_t infoKey, WORD pid, uint32_t downloadId, uint16_t moduleId);
    void ResetBmlSaveState();
    void StopBmlSaveWorker();
    void BmlSaveWorkerLoop();
    void BmlSaveWriteJob(const BmlSaveJob& job);
    // 外部端末連携 (既定では無効)
    std::atomic<bool> companionRunning{ false };
    std::thread companionThread;
    std::thread companionDiscoveryThread;
    std::vector<std::thread> companionClientThreads;
    std::mutex companionClientsMutex;
    std::vector<SOCKET> companionClients;
    std::mutex companionSendMutex;
    std::mutex companionQueueMutex;
    std::vector<nlohmann::json> companionQueue;
    SOCKET companionListenSocket = INVALID_SOCKET;
    void StartCompanion();
    void StopCompanion();
    void CompanionLoop(int port, std::string bindAddress, std::string token);
    void CompanionDiscoveryLoop(int port, std::string advertiseAddress);
    void HandleCompanionClient(SOCKET client, std::string token);
    nlohmann::json CompanionStatus();
    // 受信機まわりの表示・連携 (番組情報、信号、視聴履歴、番組検索、案内表示)
    std::mutex receiverSnapshotMutex;
    nlohmann::json receiverSnapshot = nlohmann::json::object();
    nlohmann::json epgCache = nlohmann::json::array();
    ULONGLONG lastSnapshotTick = 0;
    ULONGLONG lastIniRefreshTick = 0;
    ULONGLONG lastCaptionAudioTick = 0;
    ULONGLONG lastProxySyncTick = 0;
    ULONGLONG lastDispatchCheckTick = 0;
    ULONGLONG lastEpgCacheTick = 0;
    int lastEpgCacheServiceId = -1;
    nlohmann::json viewingHistory = nlohmann::json::array();
    bool viewingHistoryLoaded = false;
    void RefreshReceiverSnapshot(bool forceEpgCache);
    nlohmann::json ReceiverSnapshot();
    nlohmann::json SearchEpgCache(const std::string& query, int genreLevel1, size_t limit);
    void LoadViewingHistory();
    void SaveViewingHistory();
    void RecordViewingHistory();
    nlohmann::json StreamingLinksJson(const std::string& title);
    void ShowChannelBanner();
    void ShowProgramCard(const TVTest::ProgramGuideProgramInfo& program, bool tuneToDataBroadcasting);
    nlohmann::json RecommendationsJson(size_t limit);
    nlohmann::json ReservationsJson();
    nlohmann::json FavoritesJson();
    nlohmann::json RecordingsJson();
    void ShowInfoList(const std::string& title, const nlohmann::json& lines, int timeoutMs);
    void ShowRecommendations();
    void ShowViewingHistoryList();
    void ShowReservationList();
    void ShowRecordingList();
    // CSボード／受信機メッセージ／放送メール (お知らせ)。
    // 本文はカード/CAS側で処理された結果を外部から受け取る前提で、
    // TSのEMMセクション自体は解釈しない (鍵・復号には触れない)。
    std::mutex noticesMutex;
    nlohmann::json notices = nlohmann::json::array();
    bool noticesLoaded = false;
    nlohmann::json pendingNoticeOverlay;
    void LoadNotices();
    void SaveNotices();
    nlohmann::json NoticesJson();
    // 検証済みのお知らせを追加する。戻り値は追加できたか (重複はfalse)。
    bool AddNotice(const nlohmann::json& notice, std::string& error);
    int MarkNoticesRead(const nlohmann::json& ids);
    void ShowCsBoard();
    void ShowPendingNoticeOverlay();
    UINT programGuideMenuBase = 0;
    void QueueCompanionMessage(const nlohmann::json& message);
    void ProcessCompanionQueue();
    void BroadcastCompanion(const nlohmann::json& message);
    bool html5Muted = false;
    std::string db4kRunningKey;
    std::string db4kWaitingEntry;
    bool GetDB4KFile(LPCWSTR path, std::vector<BYTE>& data, std::wstring& contentType);
    void CheckDB4K();
    std::string ListDB4KFiles();
    struct DB4KPendingRequest
    {
        wil::com_ptr<ICoreWebView2WebResourceRequestedEventArgs> args;
        wil::com_ptr<ICoreWebView2Deferral> deferral;
        std::wstring path;
        ULONGLONG deadline = 0;
    };
    std::vector<DB4KPendingRequest> db4kPending;
    bool RespondDB4KFile(ICoreWebView2WebResourceRequestedEventArgs* args, const std::wstring& path);
    void ProcessDB4KPending();
    nlohmann::json html5LastVideo;
    double html5Scale = 0;
    void ApplyHtml5Video();

    static LRESULT CALLBACK EventCallback(UINT Event, LPARAM lParam1, LPARAM lParam2, void* pClientData);
    static INT_PTR CALLBACK RemoteControlDlgProc(HWND hDlg, UINT uMsg, WPARAM wParam, LPARAM lParam, void* pClientData);
    static INT_PTR CALLBACK PanelRemoteControlDlgProc(HWND hDlg, UINT uMsg, WPARAM wParam, LPARAM lParam, void* pClientData);
    static INT_PTR CALLBACK SettingsDlgProc(HWND hDlg, UINT uMsg, WPARAM wParam, LPARAM lParam, void* pClientData);
    static BOOL CALLBACK StreamCallback(BYTE* pData, void* pClientData);
    static LRESULT CALLBACK MessageWndProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam);
    static BOOL CALLBACK WindowMessageCallback(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam, LRESULT* pResult, void* pUserData);

public:
    virtual bool GetPluginInfo(TVTest::PluginInfo* pInfo);
    virtual bool Initialize();
    virtual bool Finalize();
};

std::string wstrToUTF8String(const wchar_t* ws)
{
    if (!ws || !*ws)
    {
        return {};
    }
    auto size = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (size <= 1)
    {
        return {};
    }
    std::string result(size, 0);
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, &result[0], size, nullptr, nullptr);
    result.resize(size - 1);
    return result;
}

// TVTest APIの固定長配列 (szServiceName[32]等) 用。終端が無い場合でも
// 配列の外を読まないよう、最大長で打ち切って変換する。
template <size_t N>
std::string wstrArrayToUTF8String(const wchar_t (&ws)[N])
{
    size_t length = 0;
    while (length < N && ws[length] != L'\0')
    {
        length++;
    }
    if (length == 0)
    {
        return {};
    }
    auto size = WideCharToMultiByte(CP_UTF8, 0, ws, (int)length, nullptr, 0, nullptr, nullptr);
    if (size <= 0)
    {
        return {};
    }
    std::string result(size, 0);
    WideCharToMultiByte(CP_UTF8, 0, ws, (int)length, &result[0], size, nullptr, nullptr);
    return result;
}

std::wstring utf8StrToWString(const char* s)
{
    if (!s || !*s)
    {
        return {};
    }
    auto size = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (size <= 1)
    {
        return {};
    }
    std::wstring result(size, 0);
    MultiByteToWideChar(CP_UTF8, 0, s, -1, &result[0], size);
    result.resize(size - 1);
    return result;
}

// 不正なUTF-8を含む文字列でも例外を投げず、置換してJSON化する。
// 放送由来・外部由来の文字列をdumpする経路は原則こちらを使う。
std::string SafeJsonDump(const nlohmann::json& json)
{
    return json.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

// WebMessage等の外部入力から型安全にフィールドを取り出す。
// 欠落・型違いの場合は既定値を返し、例外を投げない。
template <typename T>
T JsonFieldOr(const nlohmann::json& json, const char* key, T defaultValue)
{
    auto it = json.find(key);
    if (it == json.end())
    {
        return defaultValue;
    }
    try
    {
        return it->get<T>();
    }
    catch (const std::exception&)
    {
        return defaultValue;
    }
}

// 例外をC/COM境界の外へ出さず、TVTestのログに残すための共通処理。
void LogCaughtException(TVTest::CTVTestApp* app, const wchar_t* where, const std::exception& e)
{
    if (!app)
    {
        return;
    }
    auto message = std::wstring(L"例外を捕捉しました (") + where + L"): "
        + utf8StrToWString(e.what());
    app->AddLog(message.c_str(), TVTest::LOG_TYPE_ERROR);
}

void LogCaughtUnknownException(TVTest::CTVTestApp* app, const wchar_t* where)
{
    if (!app)
    {
        return;
    }
    auto message = std::wstring(L"不明な例外を捕捉しました (") + where + L")";
    app->AddLog(message.c_str(), TVTest::LOG_TYPE_ERROR);
}

// 初期化・初期送信の1ステップだけを例外分離する。1つ失敗しても
// 後段の必須処理 (webViewLoaded設定やproxySession生成など) を
// 飛ばさないためのもの。失敗はTVTestログに残して続行する。
template <typename F>
void RunGuarded(TVTest::CTVTestApp* app, const wchar_t* where, F&& func)
{
    try
    {
        func();
    }
    catch (const std::exception& e)
    {
        LogCaughtException(app, where, e);
    }
    catch (...)
    {
        LogCaughtUnknownException(app, where);
    }
}

bool CDataBroadcastingWV2::GetPluginInfo(TVTest::PluginInfo* pInfo)
{
    pInfo->Type = TVTest::PLUGIN_TYPE_NORMAL;
    pInfo->Flags = TVTest::PLUGIN_FLAG_DISABLEONSTART | TVTest::PLUGIN_FLAG_HASSETTINGS;
    pInfo->pszPluginName = L"TVTDataBroadcastingHybrid";
    // 本プラグインは otya 氏の TVTDataBroadcastingWV2 を基にしたフォークです
    pInfo->pszCopyright = L"2022-2023 otya / Hybridcast + BS4K fork";
#ifdef TVTDATABROADCASTINGHYBRID_VERSION
    pInfo->pszDescription = L"データ放送・ハイブリッドキャスト・BS4Kデータ放送を表示" TVTDATABROADCASTINGHYBRID_VERSION;
#else
    pInfo->pszDescription = L"データ放送・ハイブリッドキャスト・BS4Kデータ放送を表示";
#endif
    return true;
}


// ルート証明書記述子診断用の小物。いずれも境界チェック済みの
// バッファに対してだけ使う。
namespace
{
uint16_t RootCertDiagU16(const BYTE* p)
{
    return static_cast<uint16_t>((p[0] << 8) | p[1]);
}

uint32_t RootCertDiagU32(const BYTE* p)
{
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16)
        | (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

std::wstring RootCertDiagHex(const BYTE* p, size_t size)
{
    static const wchar_t* digits = L"0123456789abcdef";
    std::wstring result;
    result.reserve(size * 2);
    for (size_t i = 0; i < size; i++)
    {
        result += digits[p[i] >> 4];
        result += digits[p[i] & 0x0f];
    }
    return result;
}

std::wstring RootCertDiagHexFixed(uint32_t value, int width)
{
    wchar_t buf[16] = {};
    swprintf_s(buf, L"%0*x", width, value);
    return buf;
}

// MPEG-2セクションのCRC-32 (多項式0x04C11DB7、初期値0xFFFFFFFF、
// 反転・最終XORなし)。CRCバイトまで含めて計算すると0になる。
uint32_t RootCertDiagCrc32(const BYTE* p, size_t size)
{
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < size; i++)
    {
        crc ^= static_cast<uint32_t>(p[i]) << 24;
        for (int bit = 0; bit < 8; bit++)
        {
            crc = (crc & 0x80000000u) ? ((crc << 1) ^ 0x04c11db7u) : (crc << 1);
        }
    }
    return crc;
}
} // namespace

void CDataBroadcastingWV2::ResetRootCertDiagState()
{
    std::lock_guard<std::mutex> lock(this->rootCertDiagMutex);
    this->rootCertDiagPartials.clear();
    this->rootCertDiagSeen.clear();
}

// 完成したDIIセクション1つを解釈し、ログ行をlinesへ追加する。
// 同じ内容 (PID+セクション全体のハッシュ) は二度記録しない。
void CDataBroadcastingWV2::RootCertDiagSection(WORD pid, const std::vector<BYTE>& section,
    std::vector<std::wstring>& lines)
{
    uint64_t hash = 1469598103934665603ULL;
    auto mix = [&hash](BYTE value) {
        hash ^= value;
        hash *= 1099511628211ULL;
    };
    mix(static_cast<BYTE>(pid >> 8));
    mix(static_cast<BYTE>(pid & 0xff));
    for (BYTE value : section)
    {
        mix(value);
    }
    if (this->rootCertDiagSeen.count(hash))
    {
        return;
    }
    if (this->rootCertDiagSeen.size() >= 512)
    {
        // 長時間視聴で無限に溜めない。消した分は再び記録され得る。
        this->rootCertDiagSeen.clear();
    }
    this->rootCertDiagSeen.insert(hash);

    const std::wstring pidText = L"pid=0x" + RootCertDiagHexFixed(pid, 4);
    auto headHex = [&section](size_t maxBytes) {
        return RootCertDiagHex(section.data(), (std::min)(section.size(), maxBytes));
    };
    if (section.size() < 4 || RootCertDiagCrc32(section.data(), section.size()) != 0)
    {
        lines.push_back(pidText + L" sectionLength=" + std::to_wstring(section.size())
            + L" crcError=1 headHex=" + headHex(32));
        return;
    }

    const size_t end = section.size() - 4; // 末尾CRCを除く
    size_t pos = 3;
    std::vector<std::wstring> detailLines;
    std::wstring descriptorTags;
    int rootCertCount = 0;
    auto parseFailed = [&](const wchar_t* stage) {
        lines.push_back(pidText + L" sectionLength=" + std::to_wstring(section.size())
            + L" parseError=1 stage=" + stage + L" headHex=" + headHex(32));
    };
    // 記述子列 (tag 1バイト + length 1バイト + 本体) を走査し、
    // 0xCAだけ詳細行を作る。長さが範囲を越えたらfalse。
    auto scanDescriptors = [&](size_t begin, size_t length, const std::wstring& where) -> bool {
        size_t p = begin;
        const size_t e = begin + length;
        while (p + 2 <= e)
        {
            const BYTE tag = section[p];
            const size_t descriptorLength = section[p + 1];
            if (p + 2 + descriptorLength > e)
            {
                return false;
            }
            if (descriptorTags.size() < 200)
            {
                if (!descriptorTags.empty())
                {
                    descriptorTags += L",";
                }
                descriptorTags += RootCertDiagHexFixed(tag, 2);
            }
            if (tag == 0xca)
            {
                rootCertCount++;
                const BYTE* body = section.data() + p + 2;
                const bool generic = descriptorLength >= 1 && (body[0] & 0x80) != 0;
                std::wstring interpretation;
                if (descriptorLength == 0)
                {
                    interpretation = L"empty";
                }
                else if (generic && (descriptorLength - 1) % 8 == 0)
                {
                    // 汎用ルート証明書: 先頭1バイトの後に
                    // rootCertificateId(4B)+rootCertificateVersion(4B) の繰り返し
                    interpretation = L"idVersionPairs=";
                    for (size_t i = 1; i + 8 <= descriptorLength; i += 8)
                    {
                        if (i > 1)
                        {
                            interpretation += L",";
                        }
                        interpretation += L"(id=0x" + RootCertDiagHexFixed(RootCertDiagU32(body + i), 8)
                            + L",version=0x" + RootCertDiagHexFixed(RootCertDiagU32(body + i + 4), 8) + L")";
                    }
                    if (descriptorLength == 1)
                    {
                        interpretation += L"(none)";
                    }
                }
                else if (generic)
                {
                    interpretation = L"generic but (length-1)%8="
                        + std::to_wstring((descriptorLength - 1) % 8)
                        + L", not id/version pairs";
                }
                else
                {
                    interpretation = L"non-generic reserved/other";
                    if (body[0] == 0x30)
                    {
                        interpretation += L" firstByte=0x30 (DER SEQUENCE-like)";
                    }
                }
                // 本体らしき長いデータでも先頭64バイトまでしか出さない
                const size_t headBytes = (std::min)(descriptorLength, static_cast<size_t>(64));
                detailLines.push_back(pidText + L" where=" + where
                    + L" descriptorTag=0xca descriptorLength=" + std::to_wstring(descriptorLength)
                    + L" generic=" + (generic ? L"1" : L"0")
                    + L" firstByte=0x" + (descriptorLength >= 1 ? RootCertDiagHexFixed(body[0], 2) : std::wstring(L"--"))
                    + L" headBytes=" + std::to_wstring(headBytes)
                    + (descriptorLength > headBytes ? L" truncated=1" : L"")
                    + L" headHex=" + RootCertDiagHex(body, headBytes)
                    + L" interpretation=" + interpretation);
            }
            p += 2 + descriptorLength;
        }
        return p == e;
    };

    // セクションヘッダ: table_id_extension(2) version等(1)
    // section_number(1) last_section_number(1)
    if (pos + 5 > end)
    {
        parseFailed(L"sectionHeader");
        return;
    }
    const uint16_t tableIdExtension = RootCertDiagU16(section.data() + pos);
    const int versionNumber = (section[pos + 2] >> 1) & 0x1f;
    const int sectionNumber = section[pos + 3];
    const int lastSectionNumber = section[pos + 4];
    pos += 5;
    // DSM-CCメッセージ・ヘッダ: protocolDiscriminator(1) dsmccType(1)
    // messageId(2) transactionId(4) reserved(1) adaptationLength(1)
    // messageLength(2) adaptation...
    if (pos + 12 > end)
    {
        parseFailed(L"dsmccHeader");
        return;
    }
    const BYTE protocolDiscriminator = section[pos];
    const uint16_t messageId = RootCertDiagU16(section.data() + pos + 2);
    const size_t adaptationLength = section[pos + 9];
    const size_t messageLength = RootCertDiagU16(section.data() + pos + 10);
    pos += 12;
    if (protocolDiscriminator != 0x11 || messageLength < adaptationLength
        || pos + messageLength > end)
    {
        parseFailed(L"dsmccHeader");
        return;
    }
    const size_t messageEnd = pos + messageLength;
    pos += adaptationLength;
    // DII本体: downloadId(4) blockSize(2) windowSize(1) ackPeriod(1)
    // tCDownloadWindow(4) tCDownloadScenario(4)
    // compatibilityDescriptorLength(2) compatibilityDescriptor...
    if (pos + 18 > messageEnd)
    {
        parseFailed(L"diiBody");
        return;
    }
    const uint32_t downloadId = RootCertDiagU32(section.data() + pos);
    const size_t compatibilityLength = RootCertDiagU16(section.data() + pos + 16);
    pos += 18;
    if (pos + compatibilityLength > messageEnd)
    {
        parseFailed(L"compatibilityDescriptor");
        return;
    }
    pos += compatibilityLength;
    if (pos + 2 > messageEnd)
    {
        parseFailed(L"numberOfModules");
        return;
    }
    const int numberOfModules = RootCertDiagU16(section.data() + pos);
    pos += 2;
    for (int i = 0; i < numberOfModules; i++)
    {
        // moduleId(2) moduleSize(4) moduleVersion(1) moduleInfoLength(1)
        if (pos + 8 > messageEnd)
        {
            parseFailed(L"module");
            return;
        }
        const uint16_t moduleId = RootCertDiagU16(section.data() + pos);
        const size_t moduleInfoLength = section[pos + 7];
        pos += 8;
        if (pos + moduleInfoLength > messageEnd
            || !scanDescriptors(pos, moduleInfoLength,
                L"moduleInfo moduleId=0x" + RootCertDiagHexFixed(moduleId, 4)))
        {
            parseFailed(L"moduleInfo");
            return;
        }
        pos += moduleInfoLength;
    }
    if (pos + 2 > messageEnd)
    {
        parseFailed(L"privateDataLength");
        return;
    }
    const size_t privateDataLength = RootCertDiagU16(section.data() + pos);
    pos += 2;
    if (pos + privateDataLength > messageEnd
        || !scanDescriptors(pos, privateDataLength, L"privateData"))
    {
        parseFailed(L"privateData");
        return;
    }

    // 0xCAが無いDIIも、経路が生きている証拠として1回だけ残す
    lines.push_back(pidText + L" sectionLength=" + std::to_wstring(section.size())
        + L" tableIdExtension=0x" + RootCertDiagHexFixed(tableIdExtension, 4)
        + L" version=" + std::to_wstring(versionNumber)
        + L" section=" + std::to_wstring(sectionNumber) + L"/" + std::to_wstring(lastSectionNumber)
        + L" messageId=0x" + RootCertDiagHexFixed(messageId, 4)
        + L" downloadId=0x" + RootCertDiagHexFixed(downloadId, 8)
        + L" modules=" + std::to_wstring(numberOfModules)
        + L" descriptorTags=[" + descriptorTags + L"]"
        + L" rootCertDescriptors=" + std::to_wstring(rootCertCount));
    lines.insert(lines.end(), detailLines.begin(), detailLines.end());
}

// TSペイロードの断片をPIDごとの再構成バッファへ足す。
// mayStartNewがtrueのときだけ、新しいセクションの開始を許す
// (table_id 0x3B以外は追わないので、DSM-CC DIIのPIDだけが残る)。
void CDataBroadcastingWV2::RootCertDiagAppend(WORD pid, const BYTE* data, size_t size,
    bool mayStartNew, std::vector<std::wstring>& lines)
{
    size_t pos = 0;
    while (pos < size)
    {
        auto it = this->rootCertDiagPartials.find(pid);
        if (it == this->rootCertDiagPartials.end())
        {
            if (!mayStartNew)
            {
                return;
            }
            while (pos < size && data[pos] == 0xff)
            {
                pos++; // スタッフィング
            }
            if (pos >= size || data[pos] != 0x3b)
            {
                return;
            }
            it = this->rootCertDiagPartials.emplace(pid, RootCertDiagPartial{}).first;
        }
        auto& partial = it->second;
        size_t want;
        if (partial.expected == 0)
        {
            want = (std::min)(3 - partial.data.size(), size - pos);
        }
        else
        {
            want = (std::min)(partial.expected - partial.data.size(), size - pos);
        }
        partial.data.insert(partial.data.end(), data + pos, data + pos + want);
        pos += want;
        if (partial.expected == 0 && partial.data.size() == 3)
        {
            const size_t sectionLength = ((partial.data[1] & 0x0f) << 8) | partial.data[2];
            if (sectionLength < 4 || sectionLength > 4093)
            {
                this->rootCertDiagPartials.erase(it);
                return;
            }
            partial.expected = 3 + sectionLength;
        }
        if (partial.expected != 0 && partial.data.size() >= partial.expected)
        {
            std::vector<BYTE> section = std::move(partial.data);
            this->rootCertDiagPartials.erase(it);
            this->RootCertDiagSection(pid, section, lines);
            if (!mayStartNew)
            {
                return;
            }
            // 同じパケットに次のセクションが詰まっていれば続けて読む
        }
        else if (pos >= size)
        {
            return; // 続きのパケット待ち
        }
        // ヘッダ3バイトを読んだ直後など、同じ断片内に残りがあれば続ける
    }
}

// TSパケット1つ分。Html5Debug=1のときだけStreamCallbackから呼ばれる。
void CDataBroadcastingWV2::RootCertDiagPacket(BYTE* packet)
{
    if (!packet || packet[0] != 0x47 || (packet[1] & 0x80))
    {
        return; // 同期外れ・TEI
    }
    const WORD pid = static_cast<WORD>(((packet[1] << 8) | packet[2]) & 0x1fff);
    if (pid == 0x1fff)
    {
        return; // ヌルパケット
    }
    const bool pusi = (packet[1] & 0x40) != 0;
    const int adaptationControl = (packet[3] >> 4) & 0x03;
    if (adaptationControl == 0 || adaptationControl == 2)
    {
        return; // ペイロードなし
    }
    const int continuity = packet[3] & 0x0f;
    size_t offset = 4;
    if (adaptationControl == 3)
    {
        offset += 1 + packet[4];
        if (offset >= 188)
        {
            return;
        }
    }
    std::vector<std::wstring> lines;
    {
        std::lock_guard<std::mutex> lock(this->rootCertDiagMutex);
        auto it = this->rootCertDiagPartials.find(pid);
        if (!pusi)
        {
            if (it == this->rootCertDiagPartials.end())
            {
                return; // DII再構成中のPID以外はここで終わる
            }
            if (it->second.lastContinuity >= 0)
            {
                if (continuity == it->second.lastContinuity)
                {
                    return; // 重複パケット
                }
                if (continuity != ((it->second.lastContinuity + 1) & 0x0f))
                {
                    this->rootCertDiagPartials.erase(it); // 欠落。再送を待つ
                    return;
                }
            }
            this->RootCertDiagAppend(pid, packet + offset, 188 - offset, false, lines);
        }
        else
        {
            const size_t pointer = packet[offset];
            const size_t sectionStart = offset + 1 + pointer;
            if (sectionStart > 188)
            {
                if (it != this->rootCertDiagPartials.end())
                {
                    this->rootCertDiagPartials.erase(it);
                }
                return;
            }
            if (it != this->rootCertDiagPartials.end()
                && it->second.lastContinuity >= 0
                && continuity == it->second.lastContinuity)
            {
                return; // 重複パケット
            }
            if (pointer > 0 && it != this->rootCertDiagPartials.end())
            {
                if (it->second.lastContinuity >= 0
                    && continuity != ((it->second.lastContinuity + 1) & 0x0f))
                {
                    this->rootCertDiagPartials.erase(it);
                }
                else
                {
                    // pointer_fieldの分だけ前セクションの残りを足す
                    this->RootCertDiagAppend(pid, packet + offset + 1, pointer, false, lines);
                    // ここで終わらなかった分は壊れているので捨てる
                    this->rootCertDiagPartials.erase(pid);
                }
            }
            else if (it != this->rootCertDiagPartials.end())
            {
                // 新セクション開始で前のは未完成のまま破棄
                this->rootCertDiagPartials.erase(it);
            }
            if (sectionStart < 188)
            {
                this->RootCertDiagAppend(pid, packet + sectionStart, 188 - sectionStart, true, lines);
            }
        }
        auto remaining = this->rootCertDiagPartials.find(pid);
        if (remaining != this->rootCertDiagPartials.end())
        {
            remaining->second.lastContinuity = continuity;
        }
    }
    for (const auto& line : lines)
    {
        this->DiagLog(L"rootCertDiag", line);
    }
}

// ===== BMLファイル保存 =====
// DSM-CCデータカルーセルのモジュールを再構成してファイルへ保存する。
// DII (table_id 0x3B) でモジュール一覧 (ID・サイズ・版・名前) を知り、
// DDB (table_id 0x3C) のブロックを集めて完成したら保存キューへ渡す。
// ファイルI/Oはワーカースレッド側で行い、TSスレッドを止めない。
namespace
{
std::wstring BmlSaveSanitize(const std::wstring& text, size_t maxLength)
{
    std::wstring result;
    for (wchar_t c : text)
    {
        if (c < 0x20 || c == L'\\' || c == L'/' || c == L':' || c == L'*'
            || c == L'?' || c == L'"' || c == L'<' || c == L'>' || c == L'|')
        {
            result += L'_';
        }
        else
        {
            result += c;
        }
        if (result.size() >= maxLength)
        {
            break;
        }
    }
    while (!result.empty() && (result.back() == L'.' || result.back() == L' '))
    {
        result.pop_back();
    }
    return result.empty() ? std::wstring(L"unknown") : result;
}

uint64_t BmlSaveModuleKey(WORD pid, uint32_t downloadId, uint16_t moduleId)
{
    return (static_cast<uint64_t>(pid) << 48)
        | (static_cast<uint64_t>(downloadId) << 16) | moduleId;
}

std::wstring BmlSaveDecodeName(const BYTE* data, size_t size)
{
    // モジュール名はASCII/Shift_JIS想定。印字可能範囲だけ拾う。
    std::string narrow;
    for (size_t i = 0; i < size && data[i] != 0; i++)
    {
        narrow += static_cast<char>(data[i]);
    }
    if (narrow.empty())
    {
        return {};
    }
    int length = MultiByteToWideChar(932, 0, narrow.c_str(), -1, nullptr, 0);
    if (length <= 1)
    {
        return {};
    }
    std::wstring wide(length, 0);
    MultiByteToWideChar(932, 0, narrow.c_str(), -1, &wide[0], length);
    wide.resize(length - 1);
    // パス部分は落としてファイル名だけ使う
    auto pos = wide.find_last_of(L"/\\");
    if (pos != std::wstring::npos)
    {
        wide = wide.substr(pos + 1);
    }
    return BmlSaveSanitize(wide, 80);
}
} // namespace

void CDataBroadcastingWV2::RefreshBmlSaveCache()
{
    bool enabled = this->GetIniItem(L"SaveBmlFiles", 0) != 0;
    if (enabled)
    {
        std::wstring directory = this->GetIniItem(L"SaveBmlDirectory", L"");
        if (directory.empty())
        {
            directory = (std::filesystem::path(this->baseDirectory) / L"bml").wstring();
        }
        int maxFiles = this->GetIniItem(L"SaveBmlMaxFiles", 2000);
        int maxTotalMB = this->GetIniItem(L"SaveBmlMaxTotalMB", 256);
        std::lock_guard<std::mutex> lock(this->bmlSaveQueueMutex);
        this->bmlSaveDirectory = directory;
        this->bmlSaveMaxFiles = (std::max)(1, (std::min)(maxFiles, 100000));
        this->bmlSaveMaxTotalMB = (std::max)(1, (std::min)(maxTotalMB, 65536));
        if (!this->bmlSaveThread.joinable())
        {
            this->bmlSaveStop = false;
            this->bmlSaveThread = std::thread(&CDataBroadcastingWV2::BmlSaveWorkerLoop, this);
        }
    }
    this->bmlSaveEnabled.store(enabled, std::memory_order_relaxed);
}

void CDataBroadcastingWV2::ResetBmlSaveState()
{
    std::lock_guard<std::mutex> lock(this->bmlSaveStateMutex);
    this->bmlSavePartials.clear();
    this->bmlModuleInfos.clear();
    this->bmlModulePartials.clear();
    this->bmlModulePartialBytes = 0;
    this->bmlSaveSeenHashes.clear();
}

void CDataBroadcastingWV2::StopBmlSaveWorker()
{
    this->bmlSaveEnabled.store(false, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(this->bmlSaveQueueMutex);
        this->bmlSaveStop = true;
        std::queue<BmlSaveJob> empty;
        this->bmlSaveQueue.swap(empty);
    }
    this->bmlSaveCv.notify_all();
    if (this->bmlSaveThread.joinable())
    {
        this->bmlSaveThread.join();
    }
    this->ResetBmlSaveState();
}

void CDataBroadcastingWV2::BmlSaveWorkerLoop()
{
    for (;;)
    {
        BmlSaveJob job;
        {
            std::unique_lock<std::mutex> lock(this->bmlSaveQueueMutex);
            this->bmlSaveCv.wait(lock, [this]() {
                return this->bmlSaveStop || !this->bmlSaveQueue.empty();
            });
            if (this->bmlSaveStop)
            {
                return;
            }
            job = std::move(this->bmlSaveQueue.front());
            this->bmlSaveQueue.pop();
        }
        try
        {
            this->BmlSaveWriteJob(job);
        }
        catch (...)
        {
        }
    }
}

void CDataBroadcastingWV2::BmlSaveWriteJob(const BmlSaveJob& job)
{
    std::wstring directory;
    int maxFiles = 2000;
    int maxTotalMB = 256;
    {
        std::lock_guard<std::mutex> lock(this->bmlSaveQueueMutex);
        directory = this->bmlSaveDirectory;
        maxFiles = this->bmlSaveMaxFiles;
        maxTotalMB = this->bmlSaveMaxTotalMB;
    }
    if (directory.empty())
    {
        return;
    }
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    if (ec)
    {
        return;
    }
    // 拡張子: モジュール名にあればそれ、無ければ中身から推定
    std::wstring name = job.name;
    if (name.empty() || name.find(L'.') == std::wstring::npos)
    {
        std::wstring ext = L".bin";
        const auto& d = job.data;
        auto startsWith = [&d](const char* text) {
            size_t n = strlen(text);
            return d.size() >= n && memcmp(d.data(), text, n) == 0;
        };
        if (startsWith("<?xml") || startsWith("<bml") || startsWith("<!DOCTYPE"))
        {
            ext = L".bml";
        }
        else if (d.size() >= 4 && d[0] == 0x89 && d[1] == 'P' && d[2] == 'N' && d[3] == 'G')
        {
            ext = L".png";
        }
        else if (d.size() >= 3 && d[0] == 0xff && d[1] == 0xd8 && d[2] == 0xff)
        {
            ext = L".jpg";
        }
        else if (startsWith("GIF8"))
        {
            ext = L".gif";
        }
        name = (name.empty() ? std::wstring(L"module") : name) + ext;
    }
    SYSTEMTIME st = {};
    GetLocalTime(&st);
    wchar_t stamp[32] = {};
    swprintf_s(stamp, L"%04d%02d%02d-%02d%02d%02d",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    wchar_t ids[64] = {};
    swprintf_s(ids, L"pid%04x_dl%08x_mod%04x_v%02x",
        job.pid, job.downloadId, job.moduleId, job.version & 0xff);
    std::wstring base = BmlSaveSanitize(job.service, 40) + L"_" + stamp + L"_" + ids + L"_" + name;
    auto path = std::filesystem::path(directory) / base;
    for (int suffix = 2; std::filesystem::exists(path, ec); suffix++)
    {
        path = std::filesystem::path(directory)
            / (base + L"_" + std::to_wstring(suffix));
    }
    auto tmpPath = path;
    tmpPath += L".tmp";
    {
        std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
        if (!out)
        {
            return;
        }
        out.write(reinterpret_cast<const char*>(job.data.data()),
            static_cast<std::streamsize>(job.data.size()));
        if (!out)
        {
            out.close();
            std::filesystem::remove(tmpPath, ec);
            return;
        }
    }
    std::filesystem::rename(tmpPath, path, ec);
    if (ec)
    {
        std::filesystem::remove(tmpPath, ec);
        return;
    }
    this->DiagLog(L"bmlSave", L"saved " + path.filename().wstring()
        + L" bytes=" + std::to_wstring(job.data.size()));
    // ローテーション: 自分が書いた形式のファイルだけを対象に、
    // 件数・合計容量の上限を超えた分を古い順に消す。
    struct Entry
    {
        std::filesystem::path path;
        std::filesystem::file_time_type time;
        uintmax_t size = 0;
    };
    std::vector<Entry> entries;
    uintmax_t total = 0;
    for (const auto& item : std::filesystem::directory_iterator(directory, ec))
    {
        if (ec || !item.is_regular_file(ec))
        {
            continue;
        }
        std::wstring filename = item.path().filename().wstring();
        if (filename.find(L"_dl") == std::wstring::npos
            || filename.find(L"_mod") == std::wstring::npos)
        {
            continue;
        }
        Entry entry;
        entry.path = item.path();
        entry.time = item.last_write_time(ec);
        entry.size = item.file_size(ec);
        total += entry.size;
        entries.push_back(std::move(entry));
    }
    std::sort(entries.begin(), entries.end(),
        [](const Entry& a, const Entry& b) { return a.time < b.time; });
    const uintmax_t maxTotal = static_cast<uintmax_t>(maxTotalMB) * 1024 * 1024;
    size_t index = 0;
    while (index < entries.size()
        && (entries.size() - index > static_cast<size_t>(maxFiles) || total > maxTotal))
    {
        total -= entries[index].size;
        std::filesystem::remove(entries[index].path, ec);
        index++;
    }
}

// bmlSaveStateMutex保持中に呼ぶ。完成していれば保存キューへ渡す。
void CDataBroadcastingWV2::BmlSaveTryComplete(uint64_t infoKey, WORD pid,
    uint32_t downloadId, uint16_t moduleId)
{
    auto infoIt = this->bmlModuleInfos.find(infoKey);
    if (infoIt == this->bmlModuleInfos.end() || infoIt->second.size == 0
        || infoIt->second.size > 32 * 1024 * 1024)
    {
        return;
    }
    const BmlModuleInfo info = infoIt->second;
    uint64_t partialKey = (infoKey << 8) | static_cast<uint8_t>(info.version);
    auto partialIt = this->bmlModulePartials.find(partialKey);
    if (partialIt == this->bmlModulePartials.end())
    {
        return;
    }
    // ブロック番号0から連続してサイズ分そろっているか
    std::vector<BYTE> data;
    data.reserve(info.size);
    for (uint16_t block = 0; data.size() < info.size; block++)
    {
        auto blockIt = partialIt->second.blocks.find(block);
        if (blockIt == partialIt->second.blocks.end())
        {
            return; // まだ欠けている
        }
        size_t take = (std::min)(blockIt->second.size(), info.size - data.size());
        data.insert(data.end(), blockIt->second.begin(), blockIt->second.begin() + take);
    }
    this->bmlModulePartialBytes -= (std::min)(this->bmlModulePartialBytes, partialIt->second.bytes);
    this->bmlModulePartials.erase(partialIt);
    // 重複判定: 同じ内容は二度保存しない
    uint64_t hash = 1469598103934665603ULL;
    auto mix = [&hash](BYTE value) {
        hash ^= value;
        hash *= 1099511628211ULL;
    };
    for (wchar_t c : this->bmlSaveServiceName)
    {
        mix(static_cast<BYTE>(c & 0xff));
        mix(static_cast<BYTE>(c >> 8));
    }
    for (int i = 0; i < 8; i++)
    {
        mix(static_cast<BYTE>(infoKey >> (i * 8)));
    }
    mix(static_cast<BYTE>(info.version));
    for (BYTE value : data)
    {
        mix(value);
    }
    if (this->bmlSaveSeenHashes.count(hash))
    {
        return;
    }
    if (this->bmlSaveSeenHashes.size() >= 8192)
    {
        this->bmlSaveSeenHashes.clear();
    }
    this->bmlSaveSeenHashes.insert(hash);
    BmlSaveJob job;
    job.service = this->bmlSaveServiceName;
    job.pid = pid;
    job.downloadId = downloadId;
    job.moduleId = moduleId;
    job.version = info.version;
    job.name = info.name;
    job.data = std::move(data);
    {
        std::lock_guard<std::mutex> lock(this->bmlSaveQueueMutex);
        if (this->bmlSaveStop || this->bmlSaveQueue.size() >= 64)
        {
            return;
        }
        this->bmlSaveQueue.push(std::move(job));
    }
    this->bmlSaveCv.notify_one();
}

// 完成セクション1つ (DII/DDB) を解釈する。bmlSaveStateMutex保持中に呼ぶ。
void CDataBroadcastingWV2::BmlSaveSection(WORD pid, const std::vector<BYTE>& section)
{
    if (section.size() < 20 || RootCertDiagCrc32(section.data(), section.size()) != 0)
    {
        return;
    }
    const BYTE tableId = section[0];
    const size_t end = section.size() - 4;
    size_t pos = 8; // セクションヘッダ (3+5)
    if (pos + 12 > end || section[pos] != 0x11)
    {
        return;
    }
    const uint16_t messageId = RootCertDiagU16(section.data() + pos + 2);
    const size_t adaptationLength = section[pos + 9];
    const size_t messageLength = RootCertDiagU16(section.data() + pos + 10);
    pos += 12;
    if (messageLength < adaptationLength || pos + messageLength > end)
    {
        return;
    }
    const size_t messageEnd = pos + messageLength;
    pos += adaptationLength;
    if (tableId == 0x3b && messageId == 0x1002)
    {
        // DII: downloadId(4) blockSize(2) ... compatibilityDescriptorLength(2@+16)
        if (pos + 18 > messageEnd)
        {
            return;
        }
        const uint32_t downloadId = RootCertDiagU32(section.data() + pos);
        const uint16_t blockSize = RootCertDiagU16(section.data() + pos + 4);
        const size_t compatibilityLength = RootCertDiagU16(section.data() + pos + 16);
        pos += 18;
        if (pos + compatibilityLength + 2 > messageEnd)
        {
            return;
        }
        pos += compatibilityLength;
        const int numberOfModules = RootCertDiagU16(section.data() + pos);
        pos += 2;
        for (int i = 0; i < numberOfModules; i++)
        {
            if (pos + 8 > messageEnd)
            {
                return;
            }
            const uint16_t moduleId = RootCertDiagU16(section.data() + pos);
            const uint32_t moduleSize = RootCertDiagU32(section.data() + pos + 2);
            const int moduleVersion = section[pos + 6];
            const size_t moduleInfoLength = section[pos + 7];
            pos += 8;
            if (pos + moduleInfoLength > messageEnd)
            {
                return;
            }
            // moduleInfo記述子から名前 (tag 0x02) を拾う
            std::wstring name;
            size_t p = pos;
            const size_t infoEnd = pos + moduleInfoLength;
            while (p + 2 <= infoEnd)
            {
                const BYTE tag = section[p];
                const size_t length = section[p + 1];
                if (p + 2 + length > infoEnd)
                {
                    break;
                }
                if (tag == 0x02 && length > 0)
                {
                    name = BmlSaveDecodeName(section.data() + p + 2, length);
                }
                p += 2 + length;
            }
            pos += moduleInfoLength;
            if (moduleSize == 0 || moduleSize > 32 * 1024 * 1024)
            {
                continue;
            }
            uint64_t key = BmlSaveModuleKey(pid, downloadId, moduleId);
            BmlModuleInfo info;
            info.size = moduleSize;
            info.version = moduleVersion;
            info.blockSize = blockSize;
            info.name = name;
            this->bmlModuleInfos[key] = info;
            // DDBが先にそろっていた場合に備えて完成判定
            this->BmlSaveTryComplete(key, pid, downloadId, moduleId);
        }
    }
    else if (tableId == 0x3c && messageId == 0x1003)
    {
        // DDB: downloadId(4) moduleId(2) moduleVersion(1) reserved(1)
        // blockNumber(2) blockData...
        if (pos + 10 > messageEnd)
        {
            return;
        }
        const uint32_t downloadId = RootCertDiagU32(section.data() + pos);
        const uint16_t moduleId = RootCertDiagU16(section.data() + pos + 4);
        const int moduleVersion = section[pos + 6];
        const uint16_t blockNumber = RootCertDiagU16(section.data() + pos + 8);
        pos += 10;
        if (pos >= messageEnd)
        {
            return;
        }
        uint64_t infoKey = BmlSaveModuleKey(pid, downloadId, moduleId);
        uint64_t partialKey = (infoKey << 8) | static_cast<uint8_t>(moduleVersion);
        auto& partial = this->bmlModulePartials[partialKey];
        if (partial.blocks.count(blockNumber))
        {
            return; // カルーセルの繰り返し
        }
        size_t blockBytes = messageEnd - pos;
        if (this->bmlModulePartialBytes + blockBytes > 64 * 1024 * 1024
            || this->bmlModulePartials.size() > 256)
        {
            // 溜め込み上限。古い未完成分を捨てて再送を待つ
            this->bmlModulePartials.clear();
            this->bmlModulePartialBytes = 0;
            return;
        }
        partial.blocks[blockNumber].assign(section.begin() + pos, section.begin() + messageEnd);
        partial.bytes += blockBytes;
        this->bmlModulePartialBytes += blockBytes;
        // 版がDIIと合っている場合だけ完成判定 (TryComplete側で照合)
        auto infoIt = this->bmlModuleInfos.find(infoKey);
        if (infoIt != this->bmlModuleInfos.end() && infoIt->second.version == moduleVersion)
        {
            this->BmlSaveTryComplete(infoKey, pid, downloadId, moduleId);
        }
    }
}

void CDataBroadcastingWV2::BmlSaveAppend(WORD pid, const BYTE* data, size_t size, bool mayStartNew)
{
    size_t pos = 0;
    while (pos < size)
    {
        auto it = this->bmlSavePartials.find(pid);
        if (it == this->bmlSavePartials.end())
        {
            if (!mayStartNew)
            {
                return;
            }
            while (pos < size && data[pos] == 0xff)
            {
                pos++;
            }
            if (pos >= size || (data[pos] != 0x3b && data[pos] != 0x3c))
            {
                return;
            }
            it = this->bmlSavePartials.emplace(pid, RootCertDiagPartial{}).first;
        }
        auto& partial = it->second;
        size_t want = partial.expected == 0
            ? (std::min)(3 - partial.data.size(), size - pos)
            : (std::min)(partial.expected - partial.data.size(), size - pos);
        partial.data.insert(partial.data.end(), data + pos, data + pos + want);
        pos += want;
        if (partial.expected == 0 && partial.data.size() == 3)
        {
            const size_t sectionLength = ((partial.data[1] & 0x0f) << 8) | partial.data[2];
            if (sectionLength < 4 || sectionLength > 4093)
            {
                this->bmlSavePartials.erase(it);
                return;
            }
            partial.expected = 3 + sectionLength;
        }
        if (partial.expected != 0 && partial.data.size() >= partial.expected)
        {
            std::vector<BYTE> section = std::move(partial.data);
            this->bmlSavePartials.erase(it);
            this->BmlSaveSection(pid, section);
            if (!mayStartNew)
            {
                return;
            }
        }
        else if (pos >= size)
        {
            return;
        }
    }
}

void CDataBroadcastingWV2::BmlSavePacket(BYTE* packet)
{
    if (!packet || packet[0] != 0x47 || (packet[1] & 0x80))
    {
        return;
    }
    const WORD pid = static_cast<WORD>(((packet[1] << 8) | packet[2]) & 0x1fff);
    if (pid == 0x1fff)
    {
        return;
    }
    const bool pusi = (packet[1] & 0x40) != 0;
    const int adaptationControl = (packet[3] >> 4) & 0x03;
    if (adaptationControl == 0 || adaptationControl == 2)
    {
        return;
    }
    const int continuity = packet[3] & 0x0f;
    size_t offset = 4;
    if (adaptationControl == 3)
    {
        offset += 1 + packet[4];
        if (offset >= 188)
        {
            return;
        }
    }
    std::lock_guard<std::mutex> lock(this->bmlSaveStateMutex);
    auto it = this->bmlSavePartials.find(pid);
    if (!pusi)
    {
        if (it == this->bmlSavePartials.end())
        {
            return;
        }
        if (it->second.lastContinuity >= 0)
        {
            if (continuity == it->second.lastContinuity)
            {
                return;
            }
            if (continuity != ((it->second.lastContinuity + 1) & 0x0f))
            {
                this->bmlSavePartials.erase(it);
                return;
            }
        }
        this->BmlSaveAppend(pid, packet + offset, 188 - offset, false);
    }
    else
    {
        const size_t pointer = packet[offset];
        const size_t sectionStart = offset + 1 + pointer;
        if (sectionStart > 188)
        {
            if (it != this->bmlSavePartials.end())
            {
                this->bmlSavePartials.erase(it);
            }
            return;
        }
        if (it != this->bmlSavePartials.end()
            && it->second.lastContinuity >= 0
            && continuity == it->second.lastContinuity)
        {
            return;
        }
        if (pointer > 0 && it != this->bmlSavePartials.end())
        {
            if (it->second.lastContinuity >= 0
                && continuity != ((it->second.lastContinuity + 1) & 0x0f))
            {
                this->bmlSavePartials.erase(it);
            }
            else
            {
                this->BmlSaveAppend(pid, packet + offset + 1, pointer, false);
                this->bmlSavePartials.erase(pid);
            }
        }
        else if (it != this->bmlSavePartials.end())
        {
            this->bmlSavePartials.erase(it);
        }
        if (sectionStart < 188)
        {
            this->BmlSaveAppend(pid, packet + sectionStart, 188 - sectionStart, true);
        }
    }
    auto remaining = this->bmlSavePartials.find(pid);
    if (remaining != this->bmlSavePartials.end())
    {
        remaining->second.lastContinuity = continuity;
    }
}

BOOL CALLBACK CDataBroadcastingWV2::StreamCallback(BYTE* pData, void* pClientData)
{
    auto pThis = (CDataBroadcastingWV2*)pClientData;
    // ルート証明書記述子 (0xCA) の診断。Html5Debug=1のときだけ。
    // 診断側の例外でTS処理を止めない。
    if (pThis->rootCertDiagEnabled.load(std::memory_order_relaxed))
    {
        try
        {
            pThis->RootCertDiagPacket(pData);
        }
        catch (...)
        {
        }
    }
    // BMLファイル保存。SaveBmlFiles=1のときだけ。例外でTS処理を止めない。
    if (pThis->bmlSaveEnabled.load(std::memory_order_relaxed))
    {
        try
        {
            pThis->BmlSavePacket(pData);
        }
        catch (...)
        {
        }
    }
    // SDTT (table_id 0xC3、PID 0x0028) のセクション開始だけを軽く検出して
    // 通知する。ダウンロードの実行はしない。パケット自体は従来どおり
    // キューへ流し、破棄もしない。SdttNotice=0で無効。
    if (pThis->sdttNoticeEnabled.load(std::memory_order_relaxed)
        && pData[0] == 0x47
        && (pData[1] & 0x40) != 0
        && (((pData[1] << 8) | pData[2]) & 0x1fff) == 0x0028
        && (pData[1] & 0x80) == 0)
    {
        int adaptationControl = (pData[3] >> 4) & 0x03;
        int offset = 4;
        if (adaptationControl == 2 || adaptationControl == 3)
        {
            offset += 1 + pData[4];
        }
        if ((adaptationControl == 1 || adaptationControl == 3)
            && offset < 188)
        {
            int sectionOffset = offset + 1 + pData[offset];
            if (sectionOffset + 8 <= 188 && pData[sectionOffset] == 0xc3)
            {
                int sectionLength = ((pData[sectionOffset + 1] & 0x0f) << 8)
                    | pData[sectionOffset + 2];
                int sectionEnd = sectionOffset + 3 + sectionLength;
                // 重複抑止キー: セクションヘッダと、同一パケット内に
                // 収まる場合は末尾CRCまで含めたハッシュ。
                uint64_t key = 1469598103934665603ULL;
                auto mix = [&key](BYTE value) {
                    key ^= value;
                    key *= 1099511628211ULL;
                };
                for (int i = 0; i < 8; i++)
                {
                    mix(pData[sectionOffset + i]);
                }
                if (sectionEnd <= 188 && sectionLength >= 9)
                {
                    for (int i = sectionEnd - 4; i < sectionEnd; i++)
                    {
                        mix(pData[i]);
                    }
                }
                ULONGLONG tick = GetTickCount64();
                ULONGLONG lastTick = pThis->lastSdttNoticeTick.load(std::memory_order_relaxed);
                if (key != pThis->lastSdttSectionKey.load(std::memory_order_relaxed)
                    && (lastTick == 0 || tick - lastTick >= 60000))
                {
                    pThis->lastSdttSectionKey.store(key, std::memory_order_relaxed);
                    pThis->lastSdttNoticeTick.store(tick, std::memory_order_relaxed);
                    if (pThis->hMessageWnd)
                    {
                        PostMessageW(pThis->hMessageWnd, WM_APP_SDTT, 0, 0);
                    }
                }
            }
        }
    }
    if (pThis->packetQueue.isAccepting() && pThis->packetQueue.enqueuePacket(pData))
    {
        PostMessageW(pThis->hMessageWnd, WM_APP_PACKET, 0, 0);
    }
    return TRUE;
}

bool CDataBroadcastingWV2::OnServiceChange()
{
    return OnServiceUpdate();
}

bool CDataBroadcastingWV2::OnChannelChange()
{
    return OnServiceUpdate();
}

bool CDataBroadcastingWV2::OnServiceUpdate()
{
    try
    {
    int numServices;
    auto serviceIndex = this->m_pApp->GetService(&numServices);
    if (serviceIndex == -1)
    {
        return true;
    }
    auto lastNetworkID = this->currentChannel.NetworkID;
    auto lastServiceID = this->currentService.ServiceID;
    this->currentChannel = {};
    this->currentChannel.Size = sizeof(this->currentChannel);
    this->m_pApp->GetCurrentChannelInfo(&this->currentChannel);
    // 過去のTVTestには音声ストリームが4より多く含まれていた場合範囲外アクセスが発生する問題があったので適当なパディングを入れる
    struct
    {
        TVTest::ServiceInfo serviceInfo;
        WORD padding[128];
    } currentService = {};
    currentService.serviceInfo.Size = sizeof(currentService.serviceInfo);
    this->m_pApp->GetServiceInfo(serviceIndex, &currentService.serviceInfo);
    this->currentService = currentService.serviceInfo;
    {
        std::lock_guard<std::mutex> lock(this->bmlSaveStateMutex);
        this->bmlSaveServiceName = this->currentService.szServiceName;
    }
    std::unordered_set<WORD> pesPIDList;
    for (auto i = 0; i < numServices; i++)
    {
        struct
        {
            TVTest::ServiceInfo serviceInfo;
            WORD padding[128];
        } serviceInfo = {};
        serviceInfo.serviceInfo.Size = sizeof(serviceInfo.serviceInfo);
        if (this->m_pApp->GetServiceInfo(i, &serviceInfo.serviceInfo))
        {
            TVTest::ElementaryStreamInfoList videoESList = {};
            TVTest::ElementaryStreamInfoList audioESList = {};
            if (this->m_pApp->GetElementaryStreamInfoList(&videoESList, TVTest::ES_MEDIA_VIDEO, serviceInfo.serviceInfo.ServiceID))
            {
                RunGuarded(this->m_pApp, L"OnServiceUpdate/VideoESList", [this, &videoESList, &pesPIDList]() {
                    for (auto i = 0; videoESList.ESList && i < videoESList.ESCount; i++)
                    {
                        pesPIDList.insert(videoESList.ESList[i].PID);
                    }
                });
                this->m_pApp->MemoryFree(videoESList.ESList);
            }
            if (this->m_pApp->GetElementaryStreamInfoList(&audioESList, TVTest::ES_MEDIA_AUDIO, serviceInfo.serviceInfo.ServiceID))
            {
                RunGuarded(this->m_pApp, L"OnServiceUpdate/AudioESList", [this, &audioESList, &pesPIDList]() {
                    for (auto i = 0; audioESList.ESList && i < audioESList.ESCount; i++)
                    {
                        pesPIDList.insert(audioESList.ESList[i].PID);
                    }
                });
                this->m_pApp->MemoryFree(audioESList.ESList);
            }
            pesPIDList.insert(serviceInfo.serviceInfo.VideoPID);
            for (auto j = 0; j < serviceInfo.serviceInfo.NumAudioPIDs && j < _countof(serviceInfo.serviceInfo.AudioPID); j++)
            {
                pesPIDList.insert(serviceInfo.serviceInfo.AudioPID[j]);
            }
        }
    }
    // 動画、音声のPESは不要なので削っておく
    this->packetQueue.setPIDsToExclude(std::move(pesPIDList));

    if (this->currentChannel.NetworkID != lastNetworkID ||
        this->currentService.ServiceID != lastServiceID)
    {
        this->currentServiceIsOneSeg = false;
        this->packetQueue.clear();
        this->ResetRootCertDiagState();
        this->ResetBmlSaveState();
        // サービスが変われば手動終了の抑止は解除し、旧サービスの
        // 生成中コールバックは世代トークンで無効化する。
        // 付随処理は個別分離し、どれが失敗しても後段のTune()を止めない。
        RunGuarded(this->m_pApp, L"OnServiceUpdate/ClearHtml5AutoStartSuppression", [this]() {
            this->ClearHtml5AutoStartSuppression();
        });
        this->BumpHtml5Generation();
        if (this->html5Creating)
        {
            this->html5StopRequested = true;
        }
        if (this->html5Active)
        {
            // service_bound_flag: サービスの切り替えでアプリケーションは終了する
            RunGuarded(this->m_pApp, L"OnServiceUpdate/StopHtml5", [this]() {
                this->StopHtml5(false);
            });
        }
        // 視聴履歴へ記録し、設定されていれば選局バナーを出す
        RunGuarded(this->m_pApp, L"OnServiceUpdate/RecordViewingHistory", [this]() {
            this->RecordViewingHistory();
        });
        RunGuarded(this->m_pApp, L"OnServiceUpdate/RefreshReceiverSnapshot", [this]() {
            this->RefreshReceiverSnapshot(true);
        });
        RunGuarded(this->m_pApp, L"OnServiceUpdate/ShowChannelBanner", [this]() {
            if (this->GetIniItem(L"ChannelBanner", 0))
            {
                this->ShowChannelBanner();
            }
        });
    }
    RunGuarded(this->m_pApp, L"OnServiceUpdate/Tune", [this]() {
        Tune();
    });
    return true;
    }
    catch (const std::exception& e)
    {
        LogCaughtException(this->m_pApp, L"OnServiceUpdate", e);
    }
    catch (...)
    {
        LogCaughtUnknownException(this->m_pApp, L"OnServiceUpdate");
    }
    return true;
}

void CDataBroadcastingWV2::RestoreVideoWindow()
{
    RECT r;
    if (GetClientRect(hContainerWnd, &r))
    {
        if (this->videoWndMoved && this->hVideoWnd && IsWindow(this->hVideoWnd))
        {
            // SetWindowPosで動かした動画ウィンドウはコンテナ全体に戻す (TVTestはWM_SIZEでは動画ウィンドウを動かさないことがある)
            SetWindowPos(this->hVideoWnd, HWND_BOTTOM, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOACTIVATE);
            this->videoWndMoved = false;
        }
        PostMessageW(hContainerWnd, WM_SIZE, SIZE_RESTORED, MAKELPARAM(r.right - r.left, r.bottom - r.top));
    }
}

BOOL CALLBACK CDataBroadcastingWV2::WindowMessageCallback(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam, LRESULT* pResult, void* pUserData)
{
    if (uMsg == WM_SIZE)
    {
        auto pThis = (CDataBroadcastingWV2*)pUserData;
        if (pThis->hContainerWnd && pThis->hMessageWnd)
        {
#if 0
            if (!pThis->invisible)
            {
                // 無理やり動画ウィンドウを移動させている都合上リサイズ時に位置大きさが初期化されてしまうので一時的に非表示にさせる
                SetWindowPos(pThis->hVideoWnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_HIDEWINDOW);
            }
#endif
            // 実際に動画ウィンドウの大きさが変わるのはメッセージ処理後なのでPostMessageでやり過ごす
            PostMessageW(pThis->hMessageWnd, WM_APP_RESIZE, 0, 0);
        }
    }
    return FALSE;
}

std::wstring CDataBroadcastingWV2::GetIniItem(const wchar_t* key, const wchar_t* def)
{
    DWORD size = 100;
    std::wstring item(size, 0);
    while (true)
    {
        auto result = GetPrivateProfileStringW(L"TVTDataBroadcastingHybrid", key, def, &item[0], size, this->iniFile.c_str());
        if (result + 1 != size)
        {
            item.resize(result);
            return item;
        }
        size *= 2;
        item.resize(size);
    }
}
INT CDataBroadcastingWV2::GetIniItem(const wchar_t* key, INT def)
{
    return GetPrivateProfileIntW(L"TVTDataBroadcastingHybrid", key, def, this->iniFile.c_str());
}

bool CDataBroadcastingWV2::SetIniItem(const wchar_t* key, const wchar_t* data)
{
    return WritePrivateProfileStringW(L"TVTDataBroadcastingHybrid", key, data, this->iniFile.c_str());
}

bool CDataBroadcastingWV2::Initialize()
{
    auto filename = wil::GetModuleFileNameW<std::wstring>(g_hinstDLL);
    std::filesystem::path path(filename);
    path.replace_extension();
    baseDirectory = path;
    resourceDirectory = path / L"resources";
    webView2DataDirectory = path / L"WebView2Data";
    webView2Directory = path / L"WebView2";
    path.replace_extension(L".ini");
    this->iniFile = path;
    m_pApp->SetEventCallback(EventCallback, this);
    m_pApp->RegisterCommand(IDC_KEY_D, L"DataButton", L"dボタン");
    m_pApp->RegisterCommand(IDC_KEY_D_OR_ENABLE_PLUGIN, L"DataButtonOrEnablePlugin", L"プラグイン有効/dボタン");
    m_pApp->RegisterCommand(IDC_KEY_UP, L"Up", L"↑");
    m_pApp->RegisterCommand(IDC_KEY_DOWN, L"Down", L"↓");
    m_pApp->RegisterCommand(IDC_KEY_LEFT, L"Left", L"←");
    m_pApp->RegisterCommand(IDC_KEY_RIGHT, L"Right", L"→");
    m_pApp->RegisterCommand(IDC_KEY_0, L"Digit0", L"0");
    m_pApp->RegisterCommand(IDC_KEY_1, L"Digit1", L"1");
    m_pApp->RegisterCommand(IDC_KEY_2, L"Digit2", L"2");
    m_pApp->RegisterCommand(IDC_KEY_3, L"Digit3", L"3");
    m_pApp->RegisterCommand(IDC_KEY_4, L"Digit4", L"4");
    m_pApp->RegisterCommand(IDC_KEY_5, L"Digit5", L"5");
    m_pApp->RegisterCommand(IDC_KEY_6, L"Digit6", L"6");
    m_pApp->RegisterCommand(IDC_KEY_7, L"Digit7", L"7");
    m_pApp->RegisterCommand(IDC_KEY_8, L"Digit8", L"8");
    m_pApp->RegisterCommand(IDC_KEY_9, L"Digit9", L"9");
    m_pApp->RegisterCommand(IDC_KEY_10, L"Digit10", L"10");
    m_pApp->RegisterCommand(IDC_KEY_11, L"Digit11", L"11");
    m_pApp->RegisterCommand(IDC_KEY_12, L"Digit12", L"12");
    m_pApp->RegisterCommand(IDC_KEY_ENTER, L"Enter", L"決定");
    m_pApp->RegisterCommand(IDC_KEY_BACK, L"Back", L"戻る");
    m_pApp->RegisterCommand(IDC_KEY_BLUE, L"BlueButton", L"青");
    m_pApp->RegisterCommand(IDC_KEY_RED, L"RedButton", L"赤");
    m_pApp->RegisterCommand(IDC_KEY_GREEN, L"GreenButton", L"緑");
    m_pApp->RegisterCommand(IDC_KEY_YELLOW, L"YellowButton", L"黄");
    m_pApp->RegisterCommand(IDC_KEY_RELOAD, L"Reload", L"再読み込み");
    m_pApp->RegisterCommand(IDC_KEY_DEVTOOL, L"OpenDevTools", L"開発者ツール");
    m_pApp->RegisterCommand(IDC_ENABLE_CAPTION, L"EnableCaption", L"字幕表示");
    m_pApp->RegisterCommand(IDC_DISABLE_CAPTION, L"DisableCaption", L"字幕非表示");
    m_pApp->RegisterCommand(IDC_TOGGLE_CAPTION, L"ToggleCaption", L"字幕表示/非表示切替");
    m_pApp->RegisterCommand(IDC_SHOW_REMOTE_CONTROL, L"ShowRemoteControl", L"リモコン表示");
    m_pApp->RegisterCommand(IDC_TASKMANAGER, L"TaskManager", L"タスクマネージャー");
    // VCRキー (HTML5アプリケーション向け。キーセットにVCRが含まれる場合のみ送る)
    m_pApp->RegisterCommand(IDC_KEY_VCR_PLAY, L"VcrPlay", L"再生");
    m_pApp->RegisterCommand(IDC_KEY_VCR_PAUSE, L"VcrPause", L"一時停止");
    m_pApp->RegisterCommand(IDC_KEY_VCR_PLAY_PAUSE, L"VcrPlayPause", L"再生/一時停止");
    m_pApp->RegisterCommand(IDC_KEY_VCR_STOP, L"VcrStop", L"停止");
    m_pApp->RegisterCommand(IDC_KEY_VCR_FAST_FWD, L"VcrFastFwd", L"早送り");
    m_pApp->RegisterCommand(IDC_KEY_VCR_REWIND, L"VcrRewind", L"巻き戻し");
    m_pApp->RegisterCommand(IDC_KEY_VCR_TRACK_NEXT, L"VcrTrackNext", L"次へ");
    m_pApp->RegisterCommand(IDC_KEY_VCR_TRACK_PREV, L"VcrTrackPrev", L"前へ");
    // HTML5アプリケーションの手動終了 (AUTOSTARTの即再起動を抑止する)
    m_pApp->RegisterCommand(IDC_STOP_HTML5, L"StopHtml5", L"HTML5アプリ終了");
    m_pApp->RegisterCommand(IDC_SHOW_CHANNEL_BANNER, L"ShowChannelBanner", L"チャンネルバナー表示");
    m_pApp->RegisterCommand(IDC_SHOW_RECOMMENDATIONS, L"ShowRecommendations", L"おすすめ番組表示");
    m_pApp->RegisterCommand(IDC_SHOW_VIEWING_HISTORY, L"ShowViewingHistory", L"視聴履歴表示");
    m_pApp->RegisterCommand(IDC_SHOW_RESERVATIONS, L"ShowReservations", L"予約一覧表示");
    m_pApp->RegisterCommand(IDC_SHOW_RECORDINGS, L"ShowRecordings", L"録画一覧表示");
    m_pApp->RegisterCommand(IDC_SHOW_CS_BOARD, L"ShowCsBoard", L"CSボード表示");
    // 番組表の番組に対するコマンド (ダブルクリックやキーに割り当て可能)。
    // 番組表でdボタンを押したときのデータ放送／案内表示に相当する入口。
    {
        TVTest::ProgramGuideCommandInfo guideCommand = {};
        guideCommand.Type = TVTest::PROGRAMGUIDE_COMMAND_TYPE_PROGRAM;
        guideCommand.Flags = 0;
        guideCommand.ID = ID_PROGRAMGUIDE_DATA_INFO;
        guideCommand.pszText = L"データ放送・番組案内を表示";
        guideCommand.pszName = L"DataBroadcastingInfo";
        m_pApp->RegisterProgramGuideCommand(&guideCommand, 1);
        m_pApp->EnableProgramGuideEvent(
            TVTest::PROGRAMGUIDE_EVENT_GENERAL | TVTest::PROGRAMGUIDE_EVENT_PROGRAM);
    }
    m_pApp->RegisterPluginIconFromResource(g_hinstDLL, MAKEINTRESOURCEW(IDB_PLUGIN));
    TVTest::PanelItemInfo panel = {};
    panel.Size = sizeof(panel);
    panel.Style = TVTest::PANEL_ITEM_STYLE_NEEDFOCUS;
    panel.pszIDText = L"TVTDataBroadcastingHybridPanel";
    panel.pszTitle = L"データ放送";
    panel.ID = 1;
    panel.hbmIcon = (HBITMAP)LoadImageW(g_hinstDLL, MAKEINTRESOURCEW(IDB_PLUGIN), IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION);
    m_pApp->RegisterPanelItem(&panel);
    TVTest::StatusItemInfo statusItemInfo = {};
    statusItemInfo.Size = sizeof(statusItemInfo);
    statusItemInfo.ID = 1;
    statusItemInfo.Flags = 0;
    statusItemInfo.Style = TVTest::STATUS_ITEM_STYLE_VARIABLEWIDTH;
    statusItemInfo.pszIDText = L"DataBroadcastingStatus";
    statusItemInfo.pszName = L"データ放送ステータス";
    statusItemInfo.MinWidth = 0;
    statusItemInfo.MaxWidth = -1;
    statusItemInfo.DefaultWidth = TVTest::StatusItemWidthByFontSize(10);
    statusItemInfo.MinHeight = 0;
    m_pApp->RegisterStatusItem(&statusItemInfo);
    this->useTVTestVolume = this->GetIniItem(L"UseTVTestVolume", true);
    this->useTVTestChannelCommand = this->GetIniItem(L"UseTVTestChannelCommand", true);
    this->InitHtml5();
    if (this->GetIniItem(L"AutoEnable", 0))
    {
        // Initialize()でプラグインを有効にするかPLUGIN_FLAG_ENABLEDEFAULTだとサイドパネルのプラグインボタンが押された状態にならないので遅延する
        this->CreateMessageWindow();
        PostMessageW(this->hMessageWnd, WM_APP_ENABLE_PLUGIN, 0, 0);
    }
    return true;
}

bool CDataBroadcastingWV2::Finalize()
{
    this->Disable(true);
    return true;
}

LRESULT CALLBACK CDataBroadcastingWV2::MessageWndProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
    auto pThis = (CDataBroadcastingWV2*)GetWindowLongPtrW(hWnd, GWLP_USERDATA);
    if (!pThis)
    {
        return DefWindowProcW(hWnd, uMsg, wParam, lParam);
    }
    switch (uMsg)
    {
    case WM_TIMER:
    {
        try
        {
        switch (wParam)
        {
        case IDT_SHOW_EVR_WINDOW:
        {
            SetWindowPos(pThis->hVideoWnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
            KillTimer(hWnd, wParam);
            break;
        }
        case IDT_RESIZE:
        {
            if (pThis->webViewController && !pThis->oneSegWindowIsShown)
            {
                // FIXME: Fullscreen
                // Containerウィンドウが非表示になった場合Viewウィンドウを親にする
                if (!IsWindowVisible(pThis->hWebViewWnd))
                {
                    pThis->webViewController->put_ParentWindow(pThis->hViewWnd);
                }
                // Containerウィンドウが表示されていてViewウィンドウが親ならばContainerウィンドウを親にする
                else if (IsWindowVisible(pThis->hContainerWnd))
                {
                    HWND parent;
                    if (SUCCEEDED(pThis->webViewController->get_ParentWindow(&parent)))
                    {
                        if (parent != pThis->hContainerWnd)
                        {
                            pThis->webViewController->put_ParentWindow(pThis->hContainerWnd);
                        }
                    }
                }
                RECT rect;
                if (GetClientRect(pThis->hContainerWnd, &rect))
                {
                    if (memcmp(&pThis->containerRect, &rect, sizeof(RECT)))
                    {
                        pThis->containerRect = rect;
                        pThis->webViewController->put_Bounds(rect);
                        pThis->UpdateHtml5Bounds();
                    }
                }
                if (!pThis->invisible)
                {
                    pThis->ResizeVideoWindow();
                }
            }
            // ini再読み取りは10秒に1回だけ (毎秒ファイルへ触らない)
            {
                ULONGLONG tick = GetTickCount64();
                if (tick - pThis->lastIniRefreshTick >= 10000)
                {
                    pThis->lastIniRefreshTick = tick;
                    RunGuarded(pThis->m_pApp, L"WM_TIMER/SdttNotice", [pThis]() {
                        pThis->sdttNoticeEnabled = BroadcastSettings::ParseBroadcastBool(
                            pThis->GetIniItem(L"SdttNotice", L"1"), true);
                    });
                    RunGuarded(pThis->m_pApp, L"WM_TIMER/Html5Debug", [pThis]() {
                        pThis->RefreshHtml5DebugCache();
                    });
                }
            }
            if (pThis->bmlNativeRenderer) { pThis->bmlNativeRenderer->Resize(); }
            RunGuarded(pThis->m_pApp, L"WM_TIMER/CheckDB4K", [pThis]() { pThis->CheckDB4K(); });
            RunGuarded(pThis->m_pApp, L"WM_TIMER/CheckReservations", [pThis]() { pThis->CheckReservations(); });
            RunGuarded(pThis->m_pApp, L"WM_TIMER/ApplyCaptionAudioMode", [pThis]() { pThis->ApplyCaptionAudioMode(); });
            RunGuarded(pThis->m_pApp, L"WM_TIMER/RefreshReceiverSnapshot", [pThis]() { pThis->RefreshReceiverSnapshot(false); });
            break;
        }
        }
        }
        catch (const std::exception& e)
        {
            LogCaughtException(pThis->m_pApp, L"WM_TIMER", e);
        }
        catch (...)
        {
            LogCaughtUnknownException(pThis->m_pApp, L"WM_TIMER");
        }
        break;
    }
    case WM_APP_DB4K:
    {
        RunGuarded(pThis->m_pApp, L"WM_APP_DB4K/CheckDB4K", [pThis]() { pThis->CheckDB4K(); });
        break;
    }
    case WM_APP_IRDID:
    {
        // 別スレッドでのカードID読み取り完了。WebViewへ反映する
        RunGuarded(pThis->m_pApp, L"WM_APP_IRDID/PostIRDID", [pThis]() { pThis->PostIRDID(); });
        break;
    }
    case WM_APP_COMPANION:
    {
        RunGuarded(pThis->m_pApp, L"WM_APP_COMPANION/ProcessCompanionQueue", [pThis]() { pThis->ProcessCompanionQueue(); });
        break;
    }
    case WM_APP_SDTT:
    {
        // SDTT受信の通知のみ。ダウンロード実行や書き換えはしない。
        RunGuarded(pThis->m_pApp, L"WM_APP_SDTT", [pThis]() {
            pThis->m_pApp->AddLog(L"ソフトウェア更新情報 (SDTT) を受信しました。ダウンロードは実行しません。",
                TVTest::LOG_TYPE_INFORMATION);
            pThis->ShowInfoList("ソフトウェア更新情報",
                nlohmann::json::array({ "ソフトウェア更新情報 (SDTT) を受信しました。ダウンロードは実行しません。" }),
                15000);
        });
        break;
    }
    case WM_APP_NOTICE:
    {
        RunGuarded(pThis->m_pApp, L"WM_APP_NOTICE/ShowPendingNoticeOverlay", [pThis]() { pThis->ShowPendingNoticeOverlay(); });
        break;
    }
    case WM_APP_RESIZE:
    {
        RunGuarded(pThis->m_pApp, L"WM_APP_RESIZE", [pThis, lParam]() {
        if (pThis->webViewController && !pThis->oneSegWindowIsShown)
        {
#if 0
            if (pThis->hVideoWnd)
            {
                SetTimer(pThis->hMessageWnd, IDT_SHOW_EVR_WINDOW, 50, nullptr);
            }
#endif
            RECT rect;
            if (GetClientRect(pThis->hContainerWnd, &rect))
            {
                pThis->containerRect = rect;
                RECT prev;
                if (SUCCEEDED(pThis->webViewController->get_Bounds(&prev)))
                {
                    if (memcmp(&prev, &rect, sizeof(prev)))
                    {
                        pThis->webViewController->put_Bounds(rect);
                    }
                    pThis->UpdateHtml5Bounds();
                }
            }
        }
        });
        break;
    }
    case WM_APP_PACKET:
    {
        RunGuarded(pThis->m_pApp, L"WM_APP_PACKET", [pThis, lParam]() {
        if (!pThis->webView || !pThis->webViewLoaded)
        {
            // キューを消費しない
            return;
        }
        // スレッドが失速して回復したときなどに応答を維持するためメッセージごとの処理数を制限
        for (int popCount = 0; popCount < 5; popCount++)
        {
            auto packets = pThis->packetQueue.pop();
            if (!packets)
            {
                break;
            }
            WCHAR head[] = LR"({"type":"streamBase64","data":")";
            WCHAR tail[] = LR"("})";
            auto packetBlockSize = packets.value().size();
            auto packetSize = pThis->packetQueue.packetSize;
            size_t size = _countof(head) - 1 + (packetBlockSize + 2) / 3 * 4 /* Base64 */ + _countof(tail) + 1;
            if (pThis->packetsToJsonBuf.size() < size)
            {
                pThis->packetsToJsonBuf.resize(size);
            }
            {
                auto buf = pThis->packetsToJsonBuf.data();
                wcscpy_s(buf, size, head);
                size_t pos = 0;
                pos += wcslen(head);
                auto buffer = packets.value().data();
                static const WCHAR base64[66] = L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=";
                for (size_t i = 0; i < packetBlockSize; i += 3)
                {
                    buf[pos] = base64[buffer[i] >> 2];
                    pos += 1;
                    buf[pos] = base64[((buffer[i] & 3) << 4) | (i + 1 < packetBlockSize ? buffer[i + 1] >> 4 : 0)];
                    pos += 1;
                    buf[pos] = base64[i + 1 < packetBlockSize ? ((buffer[i + 1] & 15) << 2) |
                                                                (i + 2 < packetBlockSize ? buffer[i + 2] >> 6 : 0) : 64];
                    pos += 1;
                    buf[pos] = base64[i + 2 < packetBlockSize ? buffer[i + 2] & 63 : 64];
                    pos += 1;
                }
                wcscpy_s(buf + pos, size - pos, tail);
                auto hr = pThis->webView->PostWebMessageAsJson(buf);
            }
            pThis->packetQueue.recycle(std::move(packets.value()));
        }
        });
        break;
    }
    case WM_APP_RESPONSE:
    {
        RunGuarded(pThis->m_pApp, L"WM_APP_RESPONSE", [pThis, lParam]() {
        auto response = std::unique_ptr<DeferralResponse>((DeferralResponse*)lParam);
        try
        {
        if (!pThis->webView || !response || !response->deferral || !response->args)
        {
            return;
        }
        auto webView2 = pThis->webView.try_query<ICoreWebView2_2>();
        if (!webView2)
        {
            response->deferral->Complete();
            return;
        }
        wil::com_ptr<ICoreWebView2Environment> env;
        auto hr = webView2->get_Environment(env.put());
        if (FAILED(hr))
        {
            response->deferral->Complete();
            return;
        }
        wil::com_ptr<ICoreWebView2WebResourceResponse> webResponse;
        wil::com_ptr<IStream> stm;
        auto  hGlobal = GlobalAlloc(GMEM_MOVEABLE | GMEM_NODISCARD, response->content.size());
        if (!hGlobal)
        {
            response->deferral->Complete();
            return;
        }
        auto mem = GlobalLock(hGlobal);
        memcpy(mem, response->content.data(), response->content.size());
        GlobalUnlock(hGlobal);
        if (FAILED(CreateStreamOnHGlobal(hGlobal, TRUE, stm.put())))
        {
            response->deferral->Complete();
            return;
        }
        std::wistringstream iss(response->headers);
        std::wostringstream replacedHeader;
        std::wstring header;
        while (std::getline(iss, header))
        {
            if (!_wcsnicmp(header.c_str(), L"Access-Control-Allow-Origin", wcslen(L"Access-Control-Allow-Origin")))
            {
            }
            else if (header != L"\r")
            {
                replacedHeader << header;
                replacedHeader << L"\n";
            }
        }
        hr = env->CreateWebResourceResponse(stm.get(), response->statusCode, response->statusCodeText.c_str(), replacedHeader.str().c_str(), webResponse.put());
        if (FAILED(hr))
        {
            response->deferral->Complete();
            return;
        }
        wil::com_ptr<ICoreWebView2HttpResponseHeaders> responseHeaders;
        hr = webResponse->get_Headers(responseHeaders.put());
        if (FAILED(hr))
        {
            response->deferral->Complete();
            return;
        }
        responseHeaders->AppendHeader(L"Access-Control-Allow-Origin", L"https://tvtdatabroadcastinghybrid.invalid");
        response->args->put_Response(webResponse.get());
        response->deferral->Complete();
        }
        catch (...)
        {
            // 例外時もdeferralを完了させ、WebView側を待ち状態に残さない
            if (response && response->deferral)
            {
                response->deferral->Complete();
            }
            throw;
        }
        });
        break;
    }
    case WM_APP_INPUT:
    {
        RunGuarded(pThis->m_pApp, L"WM_APP_INPUT", [pThis, lParam]() {
        TVTest::ShowDialogInfo Info = {};
        Info.Size = sizeof(Info);

        Info.Flags = TVTest::SHOW_DIALOG_FLAG_MODELESS;
        Info.hinst = g_hinstDLL;
        Info.pszTemplate = MAKEINTRESOURCE(IDD_INPUT);
        Info.pMessageFunc = InputDialog::DlgProc;
        pThis->inputDialog = std::unique_ptr<InputDialog>((InputDialog*)lParam);
        Info.pClientData = pThis->inputDialog.get();
        Info.hwndOwner = pThis->m_pApp->GetFullscreen() ? pThis->GetFullscreenWindow() : pThis->m_pApp->GetAppWindow();

        auto hWnd = (HWND)pThis->m_pApp->ShowDialog(&Info);
        if (hWnd)
        {
            RECT dialogRect;
            RECT rect;
            if (GetWindowRect(hWnd, &dialogRect) && GetWindowRect(Info.hwndOwner, &rect))
            {
                // 中央に配置
                auto x = (rect.right + rect.left) / 2 - (dialogRect.right - dialogRect.left) / 2;
                auto y = (rect.bottom + rect.top) / 2 - (dialogRect.bottom - dialogRect.top) / 2;
                RECT moved = { x, y, x + dialogRect.right - dialogRect.left, y + dialogRect.bottom - dialogRect.top };
                // 範囲外の場合や作業領域からはみ出る場合は移動させない
                auto monitor = MonitorFromRect(&moved, MONITOR_DEFAULTTONULL);
                MONITORINFO monitorInfo = { sizeof(MONITORINFO) };
                if (monitor && GetMonitorInfoW(monitor, &monitorInfo))
                {
                    if (monitorInfo.rcWork.left <= moved.left && monitorInfo.rcWork.top <= moved.top && monitorInfo.rcWork.right >= moved.right && monitorInfo.rcWork.bottom >= moved.bottom)
                    {
                        SetWindowPos(hWnd, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER);
                    }
                }
            }
            ShowWindow(hWnd, SW_SHOW);
        }
        });
        break;
    }
    case WM_APP_ENABLE_PLUGIN:
        RunGuarded(pThis->m_pApp, L"WM_APP_ENABLE_PLUGIN", [pThis]() {
            pThis->m_pApp->EnablePlugin(true);
        });
        return 0;
    }
    return DefWindowProcW(hWnd, uMsg, wParam, lParam);
}

HWND CDataBroadcastingWV2::GetFullscreenWindow()
{
    TVTest::HostInfo info = {};
    info.Size = sizeof(info);
    std::wstring appName(L"TVTest");
    if (this->m_pApp->GetHostInfo(&info))
    {
        appName = info.pszAppName;
    }
    struct Args
    {
        std::wstring fullscreenClass;
        HWND containerWnd;
    } args = { appName + L" Fullscreen" , nullptr };
    // フルスクリーンのとき
    EnumThreadWindows(GetCurrentThreadId(), [](HWND hWnd, LPARAM lParam) -> BOOL {
        auto args = (Args*)lParam;
        WCHAR className[100];
        if (GetClassNameW(hWnd, className, _countof(className)))
        {
            if (!wcscmp(className, args->fullscreenClass.c_str()))
            {
                args->containerWnd = hWnd;
                return false;
            }
        }
        return true;
    }, (LPARAM)&args);
    return args.containerWnd;
}

void CDataBroadcastingWV2::OnFilterGraphInitialized(TVTest::FilterGraphInfo* pInfo)
{
    bool isRenderless = false;
    this->graphBuilder = pInfo->pGraphBuilder;
    this->basicVideoProbed = false;
    this->videoWndMoved = false;
    // VMR9
    if (SUCCEEDED(pInfo->pGraphBuilder->FindFilterByName(L"VMR9", this->vmr9Renderer.put())))
    {
        auto filterConfig = this->vmr9Renderer.query<IVMRFilterConfig9>();
        VMR9Mode mode;
        if (FAILED(filterConfig->GetRenderingMode((DWORD*)&mode)) || mode != VMR9Mode_Windowless)
        {
            // VMR9 (Renderless)
            // TVTest Video Container側の大きさを変えればいいけど字幕の位置も変わってしまう
            this->vmr9Renderer = nullptr;
            this->m_pApp->AddLog(L"VMR9 (Renderless)は非推奨", TVTest::LOG_TYPE_WARNING);
            isRenderless = true;
        }
    }
    // VMR7
    else if (SUCCEEDED(pInfo->pGraphBuilder->FindFilterByName(L"VMR7", this->vmr7Renderer.put())) || SUCCEEDED(pInfo->pGraphBuilder->FindFilterByName(L"VMR", this->vmr7Renderer.put())))
    {
        auto filterConfig = this->vmr7Renderer.try_query<IVMRFilterConfig>();
        VMRMode mode;
        if (filterConfig && (FAILED(filterConfig->GetRenderingMode((DWORD*)&mode)) || mode != VMRMode_Windowless))
        {
            // VMR7 (Renderless)
            // TVTest Video Container側の大きさを変えればいいけど字幕の位置も変わってしまう
            this->vmr7Renderer = nullptr;
            this->m_pApp->AddLog(L"VMR7 (Renderless)は非推奨", TVTest::LOG_TYPE_WARNING);
            isRenderless = true;
        }
    }
    // システムデフォルト
    else if (SUCCEEDED(pInfo->pGraphBuilder->QueryInterface(this->basicVideo.put())))
    {
        long l, t, w, h;
        if (FAILED(this->basicVideo->GetDestinationPosition(&l, &t, &w, &h)))
        {
            // EVR
            this->basicVideo = nullptr;
        }
    }
    std::vector<HWND> childWindows;
    TVTest::HostInfo info = {};
    info.Size = sizeof(info);
    std::wstring appName(L"TVTest");
    if (this->m_pApp->GetHostInfo(&info))
    {
        appName = info.pszAppName;
    }
    auto splitterClass = appName + L" Splitter";
    auto viewClass = appName + L" View";
    auto videoContainerClass = appName + L" Video Container";
    this->hViewWnd = FindWindowExW(FindWindowExW(this->m_pApp->GetAppWindow(), nullptr, splitterClass.c_str(), nullptr), nullptr, viewClass.c_str(), nullptr);
    this->hContainerWnd = FindWindowExW(this->hViewWnd, nullptr, videoContainerClass.c_str(), nullptr);
    if (!this->hContainerWnd)
    {
        auto fullscreenWnd = this->GetFullscreenWindow();
        this->hViewWnd = FindWindowExW(FindWindowExW(fullscreenWnd, nullptr, splitterClass.c_str(), nullptr), nullptr, viewClass.c_str(), nullptr);
        this->hContainerWnd = FindWindowExW(this->hViewWnd, nullptr, videoContainerClass.c_str(), nullptr);
    }
    // まず動画ウィンドウをクラス名で検索してみる
    // 0.10
    this->hVideoWnd = FindWindowExW(this->hContainerWnd, nullptr, L"LibISDB EVR Video Window", nullptr);
    if (this->hVideoWnd == nullptr)
    {
        // 0.9
        this->hVideoWnd = FindWindowExW(this->hContainerWnd, nullptr, L"Bon DTV EVR Video Window", nullptr);
    }
    if (this->hVideoWnd == nullptr)
    {
        this->hVideoWnd = FindWindowExW(this->hContainerWnd, nullptr, L"madVR", nullptr);
    }
    if (this->hVideoWnd == nullptr)
    {
        // 0.10 MPC Video Renderer
        this->hVideoWnd = FindWindowExW(this->hContainerWnd, nullptr, L"LibISDB MPCVR Video Window", nullptr);
    }
    // 見つからなければNotification BarでもなくPseudo OSDでもないウィンドウを動画ウィンドウとする
    if (this->hVideoWnd == nullptr)
    {
        auto notifBarClass = appName + L" Notification Bar";
        auto pseudoOSDClass = appName + L" Pseudo OSD";
        EnumChildWindows(this->hContainerWnd, [](HWND hWnd, LPARAM lParam) -> BOOL {
            auto childWindows = (std::vector<HWND>*)lParam;
            childWindows->push_back(hWnd);
            return true;
        }, (LPARAM)&childWindows);
        for (auto it = std::rbegin(childWindows); it != std::rend(childWindows); ++it)
        {
            auto hWnd = *it;
            if (GetParent(hWnd) != this->hContainerWnd)
            {
                continue;
            }
            WCHAR className[100];
            if (GetClassNameW(hWnd, className, _countof(className)))
            {
                if (className == notifBarClass || className == pseudoOSDClass)
                {
                    continue;
                }
                if (hWnd == hWebViewWnd || hWnd == this->hHtml5WebViewWnd || !wcsncmp(className, L"Chrome_WidgetWin_", wcslen(L"Chrome_WidgetWin_")))
                {
                    continue;
                }
                this->hVideoWnd = hWnd;
            }
        }
    }
    if (isRenderless)
    {
        this->hVideoWnd = this->hContainerWnd;
        this->hContainerWnd = GetParent(this->hContainerWnd);
    }
    if (this->deferWebView)
    {
        this->deferWebView = false;
        this->InitWebView2();
    }
    if (this->hVideoWnd)
    {
        // madVR EVR EVR (Custom Renderer)
        SetWindowPos(this->hVideoWnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    if (this->basicVideo)
    {
        this->hVideoWnd = nullptr;
    }
    this->ResizeVideoWindow();
}

void CDataBroadcastingWV2::OnFilterGraphFinalize(TVTest::FilterGraphInfo* pInfo)
{
    this->graphBuilder = nullptr;
    this->basicVideoProbed = false;
    this->videoWndMoved = false;
    this->basicVideo = nullptr;
    this->vmr7Renderer = nullptr;
    this->vmr9Renderer = nullptr;
    this->hVideoWnd = nullptr;
}

void CDataBroadcastingWV2::InitWebView2()
{
    // BML自前レンダラー第1段階: ini BmlRenderer=native のときだけ
    // QuickJS-NG + Direct2D基盤を初期化する。失敗時はWebView2へ
    // フォールバックし、既定 (webview) では何もしない。
    // CSSカスケード/レイアウト/ペイント本体は次段階で未実装のため、
    // BML描画自体は当面WebView2経路が担う。
    if (!this->bmlNativeRenderer &&
        this->GetIniItem(L"BmlRenderer", L"webview") == L"native" &&
        this->hContainerWnd)
    {
        auto renderer = std::make_unique<BmlNativeRenderer>();
        std::wstring error;
        if (renderer->Initialize(this->hContainerWnd, error))
        {
            this->bmlNativeRenderer = std::move(renderer);
            this->m_pApp->AddLog(L"BML自前レンダラー基盤を初期化しました (第1段階)",
                TVTest::LOG_TYPE_INFORMATION);
            this->DiagLog(L"bml-native", L"initialized stage=1");
        }
        else
        {
            this->m_pApp->AddLog((L"BML自前レンダラー初期化失敗、WebView2へフォールバック: " + error).c_str(),
                TVTest::LOG_TYPE_WARNING);
            this->DiagLog(L"bml-native", L"init failed, fallback to webview: " + error);
        }
    }
    if (!this->hContainerWnd)
    {
        this->deferWebView = true;
        return;
    }
    LPCWSTR webView2Directory = nullptr;
    if (std::filesystem::is_directory(std::filesystem::path(this->webView2Directory) / L"EBWebView"))
    {
        webView2Directory = this->webView2Directory.c_str();
    }
    auto resourceDirectory = this->GetIniItem(L"ResourceDirectory", this->resourceDirectory.c_str());
    if (!std::filesystem::is_directory(resourceDirectory))
    {
        MessageBoxW(this->m_pApp->GetAppWindow(), (L"リソースディレクトリが見つかりません。\n" + resourceDirectory).c_str(), L"TVTDataBroadcastingHybrid", MB_ICONERROR | MB_OK);
        this->m_pApp->EnablePlugin(false);
        return;
    }
    auto options = Microsoft::WRL::Make<CoreWebView2EnvironmentOptions>();
    std::wstring browserArgs =
        L"--autoplay-policy=no-user-gesture-required "
        L"--disable-features=msSmartScreenProtection "
        // IWebView2Controller3::put_RasterizationScaleに1.0を指定すればいいはずだけどリサイズがうまくいかなかったり挙動が謎なのでコマンドラインを使う
        // 副作用として開発者ツールやタスクマネージャーのウィンドウ枠含めたスケーリングが100%固定になる
        L"--force-device-scale-factor=1";
    if (this->GetIniItem(L"Html5Debug", 0))
    {
        browserArgs += L" --remote-debugging-port=9222";
    }
    options->put_AdditionalBrowserArguments(browserArgs.c_str());
    auto result = CreateCoreWebView2EnvironmentWithOptions(webView2Directory, this->webView2DataDirectory.c_str(), options.Get(),
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [this, resourceDirectory](HRESULT result, ICoreWebView2Environment* env) -> HRESULT {
        if (!env)
        {
            wchar_t buf[9]{};
            _itow_s(result, buf, 16);
            MessageBoxW(this->m_pApp->GetAppWindow(), (std::wstring(L"WebView2を初期化できませんでした。(ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler)\nHRESULT = 0x") + buf).c_str(), L"TVTDataBroadcastingHybrid", MB_ICONERROR | MB_OK);
            this->m_pApp->EnablePlugin(false);
            return S_OK;
        }
        this->webViewEnvironment = env;
        wil::unique_cotaskmem_string ver;
        if (SUCCEEDED(env->get_BrowserVersionString(ver.put())))
        {
            this->m_pApp->AddLog((std::wstring(L"WebView2 version: ") + ver.get()).c_str(), TVTest::LOG_TYPE_INFORMATION);
        }
        env->CreateCoreWebView2Controller(this->hMessageWnd, Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
            [env, this, resourceDirectory](HRESULT result, ICoreWebView2Controller* controller) -> HRESULT {
            if (FAILED(result))
            {
                wchar_t buf[9]{};
                _itow_s(result, buf, 16);
                MessageBoxW(this->m_pApp->GetAppWindow(), (std::wstring(L"WebView2を初期化できませんでした。(ICoreWebView2CreateCoreWebView2ControllerCompletedHandler)\nHRESULT = 0x") + buf).c_str(), L"TVTDataBroadcastingHybrid", MB_ICONERROR | MB_OK);
                this->m_pApp->EnablePlugin(false);
                return S_OK;
            }
            if (controller == nullptr) {
                this->m_pApp->AddLog(L"WebView2コントローラーを取得できませんでした。", TVTest::LOG_TYPE_ERROR);
                this->m_pApp->EnablePlugin(false);
                return S_OK;
            }
            this->webViewController = controller;
            if (FAILED(this->webViewController->get_CoreWebView2(this->webView.put())) || !this->webView)
            {
                this->m_pApp->AddLog(L"WebView2を取得できませんでした。", TVTest::LOG_TYPE_ERROR);
                this->m_pApp->EnablePlugin(false);
                return S_OK;
            }
            auto hWebViewWnd = FindWindowExW(this->hMessageWnd, nullptr, nullptr, nullptr);
            this->hWebViewWnd = hWebViewWnd;
            // ICoreWebView2_3, ICoreWebView2Controller2: 1.0.774.44
            auto controller2 = this->webViewController.try_query<ICoreWebView2Controller2>();
            if (!controller2)
            {
                MessageBoxW(this->m_pApp->GetAppWindow(), L"WebView2のバージョンが古すぎます。", L"TVTDataBroadcastingHybrid", MB_ICONERROR | MB_OK);
            }
            else
            {
                COREWEBVIEW2_COLOR c = { };
                auto ff = controller2->put_DefaultBackgroundColor(c);
            }
            wil::com_ptr<ICoreWebView2Settings> settings;
            if (SUCCEEDED(this->webView->get_Settings(settings.put())) && settings)
            {
                settings->put_IsScriptEnabled(TRUE);
                settings->put_AreDefaultScriptDialogsEnabled(TRUE);
                settings->put_IsWebMessageEnabled(TRUE);
            }

            this->webViewController->put_ParentWindow(this->hContainerWnd);
            RECT bounds;
            GetClientRect(this->hContainerWnd, &bounds);
            this->webViewController->put_Bounds(bounds);
            SetWindowPos(hWebViewWnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);

            EventRegistrationToken token;
            auto webView3 = this->webView.try_query<ICoreWebView2_3>();
            if (!webView3)
            {
                this->m_pApp->AddLog(L"WebView2のバージョンが古すぎます。(ICoreWebView2_3)", TVTest::LOG_TYPE_ERROR);
                this->m_pApp->EnablePlugin(false);
                return S_OK;
            }
            webView3->SetVirtualHostNameToFolderMapping(L"TVTDataBroadcastingHybrid.invalid", resourceDirectory.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);

            // 仮想ホスト以外へのリクエストは全てブロックする
            // 通信が有効になっている場合は内部のプロキシへの通信のみ許可する
            webView->AddWebResourceRequestedFilter(L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
            this->webView->add_WebResourceRequested(Callback<ICoreWebView2WebResourceRequestedEventHandler>(
                [this](ICoreWebView2* sender, ICoreWebView2WebResourceRequestedEventArgs* args) -> HRESULT {
                wil::com_ptr<ICoreWebView2WebResourceRequest> request;
                HRESULT hr = args->get_Request(request.put());
                if (FAILED(hr))
                {
                    return hr;
                }
                wil::unique_cotaskmem_string uri;
                hr = request->get_Uri(uri.put());
                if (FAILED(hr))
                {
                    return hr;
                }
                auto get = L"https://TVTDataBroadcastingHybrid-api.invalid/api/get/";
                auto post = L"https://TVTDataBroadcastingHybrid-api.invalid/api/post/";
                LPCWSTR proxyUrl = nullptr;
                if (!_wcsnicmp(get, uri.get(), wcslen(get)))
                {
                    proxyUrl = uri.get() + wcslen(get);
                }
                else if (!_wcsnicmp(post, uri.get(), wcslen(post)))
                {
                    proxyUrl = uri.get() + wcslen(post);
                }
                if (proxyUrl && !(this->proxySession && this->enableNetwork))
                {
                    this->DiagLog(L"network", L"BML proxy blocked proxySession=" + std::to_wstring(this->proxySession ? 1 : 0)
                        + L" enableNetwork=" + std::to_wstring(this->enableNetwork ? 1 : 0)
                        + L" url=" + DiagStripUrl(proxyUrl));
                }
                if (this->proxySession && proxyUrl && this->enableNetwork)
                {
                    return this->Proxy(args, proxyUrl);
                }
                else if (_wcsnicmp(L"https://TVTDataBroadcastingHybrid.invalid/", uri.get(), wcslen(L"https://TVTDataBroadcastingHybrid.invalid/")))
                {
                    wil::com_ptr<ICoreWebView2Environment> env;
                    auto webView2 = this->webView.try_query<ICoreWebView2_2>();
                    if (!webView2)
                    {
                        return E_NOINTERFACE;
                    }
                    hr = webView2->get_Environment(env.put());
                    if (FAILED(hr))
                    {
                        return hr;
                    }
                    wil::com_ptr<ICoreWebView2WebResourceResponse> response;
                    hr = env->CreateWebResourceResponse(nullptr, 403, L"Blocked", L"", response.put());
                    if (FAILED(hr))
                    {
                        return hr;
                    }
                    return args->put_Response(response.get());
                }
                return S_OK;
            }).Get(), &token);

            if (this->Html5DebugEnabled())
            {
                // JSコンソール/未捕捉例外をdebug.logへ (Html5Debug時のみ)
                this->webView->AddScriptToExecuteOnDocumentCreated(DiagConsoleCaptureScript(), nullptr);
            }
            this->webView->add_WebMessageReceived(Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                [this, hWebViewWnd](ICoreWebView2* webview, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                try
                {
                wil::unique_cotaskmem_string message;
                if (SUCCEEDED(args->get_WebMessageAsJson(message.put())))
                {
                    auto messageUTF8 = wstrToUTF8String(message.get());

                    auto a = nlohmann::json::parse(messageUTF8, nullptr, false);
                    if (!a.is_object() || !a.contains("type") || !a["type"].is_string())
                    {
                        return S_OK;
                    }
                    auto type = JsonFieldOr<std::string>(a, "type", std::string());
                    if (type == "diagLog")
                    {
                        this->DiagLog(L"bml-js", utf8StrToWString(JsonFieldOr<std::string>(a, "text", std::string()).c_str()));
                    }
                    else if (type == "videoChanged")
                    {
                        auto left = JsonFieldOr<double>(a, "left", 0.0);
                        auto right = JsonFieldOr<double>(a, "right", 0.0);
                        auto top = JsonFieldOr<double>(a, "top", 0.0);
                        auto bottom = JsonFieldOr<double>(a, "bottom", 0.0);
                        auto invisible = JsonFieldOr<bool>(a, "invisible", false);
                        RECT r;
                        r.left = (int)std::floor(left);
                        r.right = (int)std::ceil(right);
                        r.top = (int)std::floor(top);
                        r.bottom = (int)std::ceil(bottom);

                        this->bmlInvisible = invisible;
                        this->bmlVideoRect = r;
                        if (!this->html5Active)
                        {
                            this->invisible = invisible;
                            this->videoRect = r;
                            this->ResizeVideoWindow();
                        }
                    }
                    else if (type == "invisible")
                    {
                        auto invisible = JsonFieldOr<bool>(a, "invisible", false);
                        this->bmlInvisible = invisible;
                        if (!this->html5Active)
                        {
                            this->invisible = invisible;
                            this->ResizeVideoWindow();
                        }
                    }
                    else if (type == "status")
                    {
                        // HTML5アプリケーション表示中はそちらの文書を優先して表示する
                        if (!this->html5Active)
                        {
                            this->status.url = utf8StrToWString(JsonFieldOr<std::string>(a, "url", std::string()).c_str());
                            this->status.receiving = JsonFieldOr<bool>(a, "receiving", false);
                            this->status.loading = JsonFieldOr<bool>(a, "loading", false);
                            this->status.html5 = false;
                            this->m_pApp->StatusItemNotify(1, TVTest::STATUS_ITEM_NOTIFY_REDRAW);
                        }
                    }
                    else if (type == "tune")
                    {
                        this->TuneToService(JsonFieldOr<int>(a, "originalNetworkId", 0), JsonFieldOr<int>(a, "transportStreamId", 0), JsonFieldOr<int>(a, "serviceId", 0));
                    }
                    else if (type == "launchHtml5")
                    {
                        // autoStart:true はAUTOSTART経由。手動終了直後の同一アプリは
                        // 即再起動させない。autoStart:false は明示起動として抑止を解除する。
                        // フィールドが無い旧TSからの起動は従来どおり通す (後方互換)。
                        bool autoStartField = a.contains("autoStart") && a["autoStart"].is_boolean();
                        if (autoStartField && JsonFieldOr<bool>(a, "autoStart", false) && this->IsHtml5AutoStartSuppressed(a))
                        {
                            this->m_pApp->AddLog(L"手動終了したHTML5アプリケーションの自動再起動を抑止しました。", TVTest::LOG_TYPE_INFORMATION);
                        }
                        else
                        {
                            if (autoStartField && !JsonFieldOr<bool>(a, "autoStart", false))
                            {
                                this->ClearHtml5AutoStartSuppression();
                            }
                            this->html5StopRequested = false;
                            this->LaunchHtml5(a);
                        }
                    }
                    else if (type == "reservationReplace")
                    {
                        // 配列でない値で既存予約を全消去しない (照会・置換の正直さ)。
                        if (a.contains("reservations") && a["reservations"].is_array())
                        {
                            this->ReplaceReservations(a["reservations"]);
                        }
                        else
                        {
                            this->m_pApp->AddLog(L"予約置換メッセージが不正なため、既存の予約を保持しました。", TVTest::LOG_TYPE_WARNING);
                        }
                    }
                    else if (type == "killHtml5")
                    {
                        auto reason = (a.contains("reason") && a["reason"].is_string())
                            ? JsonFieldOr<std::string>(a, "reason", std::string()) : std::string();
                        if (reason == "manual")
                        {
                            this->MarkHtml5ManuallyStopped();
                        }
                        if (this->html5Active)
                        {
                            this->StopHtml5(false);
                        }
                        else if (this->html5Creating)
                        {
                            // 生成中の停止: 世代を進めて完了コールバックを無効化する
                            // (inl側で世代照合が前提)。
                            this->html5StopRequested = true;
                            this->BumpHtml5Generation();
                        }
                    }
                    else if (type == "captionExistent" || type == "isCaptionExistent")
                    {
                        // BML側が字幕の存在を通知する。HTML5側の
                        // isCaptionExistent常時false是正の材料にする。
                        if (a.contains("existent") && a["existent"].is_boolean())
                        {
                            this->captionExistent = JsonFieldOr<bool>(a, "existent", false);
                            this->PostToHtml5({
                                { "type", "captionExistent" },
                                { "existent", this->captionExistent },
                            });
                        }
                    }
                    else if (type == "html5Data")
                    {
                        if (this->html5Active && this->html5WebView)
                        {
                            this->html5WebView->PostWebMessageAsJson(message.get());
                        }
                    }
                    else if (type == "usedKeyList")
                    {
                        auto&& usedKeyList = a["usedKeyList"];
                        if (usedKeyList.is_object())
                        {
                            // is_boolean()は型の有無であって値ではない。
                            // falseが明示されたキーを「使用中」にしない。
                            auto boolValue = [&usedKeyList](const char* key) {
                                return usedKeyList.contains(key) && usedKeyList[key].is_boolean()
                                    && usedKeyList[key].get<bool>();
                            };
                            UsedKey usedKey{};
                            usedKey.basic = boolValue("basic");
                            usedKey.dataButton = boolValue("data-button");
                            usedKey.numericTuning = boolValue("numeric-tuning");
                            usedKey.special1 = boolValue("special-1");
                            usedKey.special2 = boolValue("special-2");
                            this->usedKey = usedKey;
                        }
                    }
                    else if (type == "input")
                    {
                        if (this->hMessageWnd)
                        {
                            auto&& allowedCharacters = a["allowedCharacters"];
                            auto cb = [this](std::unique_ptr<WCHAR[]> value)
                            {
                                if (!this->webView)
                                {
                                    return;
                                }
                                if (value)
                                {
                                    nlohmann::json msg{ { "type", "changeInput" }, { "value", wstrToUTF8String(value.get()) } };
                                    std::stringstream ss;
                                    ss << SafeJsonDump(msg);
                                    auto wjson = utf8StrToWString(ss.str().c_str());
                                    this->webView->PostWebMessageAsJson(wjson.c_str());
                                }
                                else
                                {
                                    nlohmann::json msg{ { "type", "cancelInput" } };
                                    std::stringstream ss;
                                    ss << SafeJsonDump(msg);
                                    auto wjson = utf8StrToWString(ss.str().c_str());
                                    this->webView->PostWebMessageAsJson(wjson.c_str());
                                }
                            };
                            auto inputDialog = new InputDialog(
                                utf8StrToWString(JsonFieldOr<std::string>(a, "characterType", std::string()).c_str()),
                                allowedCharacters.is_string() ? std::optional(utf8StrToWString(allowedCharacters.get<std::string>().c_str())) : std::nullopt,
                                JsonFieldOr<int>(a, "maxLength", 0),
                                utf8StrToWString(JsonFieldOr<std::string>(a, "value", std::string()).c_str()),
                                std::move(cb),
                                utf8StrToWString(JsonFieldOr<std::string>(a, "inputMode", std::string()).c_str())
                            );
                            PostMessageW(this->hMessageWnd, WM_APP_INPUT, 0, (LPARAM)inputDialog);
                        }
                    }
                    else if (type == "cancelInput")
                    {
                        this->inputDialog = nullptr;
                    }
                    else if (type == "changeAudioStream")
                    {
                        auto componentId = JsonFieldOr<int>(a, "componentId", 0);
                        auto index = JsonFieldOr<int>(a, "index", 0);
                        auto&& channelId = a["channelId"];
                        if (componentId == -1)
                        {
                            this->RestoreMainAudio();
                        }
                        else
                        {
                            Audio audio;
                            audio.componentId = (BYTE)componentId;
                            audio.index = index;
                            this->isPlayingMainAudio = false;
                            if (channelId.is_number_integer())
                            {
                                audio.setChannelId(channelId.get<int>());
                            }
                            this->SelectAudio(audio);
                        }
                    }
                    else if (type == "changeMainAudioStream")
                    {
                        auto componentId = JsonFieldOr<int>(a, "componentId", 0);
                        auto index = JsonFieldOr<int>(a, "index", 0);
                        auto&& channelId = a["channelId"];
                        Audio audio;
                        audio.componentId = (BYTE)componentId;
                        audio.index = index;
                        if (channelId.is_number_integer())
                        {
                            audio.setChannelId(channelId.get<int>());
                        }
                        if (this->isPlayingMainAudio)
                        {
                            this->SelectAudio(audio);
                        }
                    }
                    else if (type == "serviceInfo")
                    {
                        auto cProfile = JsonFieldOr<bool>(a, "cProfile", false);
                        auto serviceId = JsonFieldOr<int>(a, "serviceId", 0);
                        auto networkId = JsonFieldOr<int>(a, "networkId", 0);
                        if (this->currentService.ServiceID == serviceId && this->currentChannel.NetworkID == networkId)
                        {
                            this->currentServiceIsOneSeg = cProfile;
                            if (!cProfile)
                            {
                                this->DestroyOneSegWindow();
                            }
                        }
                    }
                    else if (type == "startBrowser")
                    {
                        auto uri = JsonFieldOr<std::string>(a, "uri", std::string());
                        auto fullscreen = JsonFieldOr<bool>(a, "fullscreen", false);
                        if (uri.starts_with("http://") || uri.starts_with("https://"))
                        {
#if 0
                            if (fullscreen)
                            {
                                this->DestroyOneSegWindow();
                            }
#endif
                            auto wuri = utf8StrToWString(uri.c_str());
                            ShellExecuteW(nullptr, L"open", wuri.c_str(), nullptr, nullptr, SW_SHOW);
                        }
                    }
                    else if (type == "openLink")
                    {
                        // 案内カードの配信リンク。httpsのみ既定ブラウザで開く。
                        auto uri = a.value("url", std::string());
                        if (uri.starts_with("https://"))
                        {
                            auto wuri = utf8StrToWString(uri.c_str());
                            ShellExecuteW(nullptr, L"open", wuri.c_str(), nullptr, nullptr, SW_SHOW);
                        }
                    }
                }
                }
                catch (const std::exception& e)
                {
                    LogCaughtException(this->m_pApp, L"WebMessageReceived", e);
                }
                catch (...)
                {
                    LogCaughtUnknownException(this->m_pApp, L"WebMessageReceived");
                }
                return S_OK;
            }).Get(), &token);

            this->webView->add_NavigationCompleted(Callback<ICoreWebView2NavigationCompletedEventHandler>(
                [this](ICoreWebView2* sender, ICoreWebView2NavigationCompletedEventArgs* args) -> HRESULT {
                try
                {
                RunGuarded(this->m_pApp, L"NavigationCompleted/ShowWebView", [this]() {
                    if (!this->webViewLoaded && this->webViewController)
                    {
                        // 動画ウィンドウといい感じに合成させるために必要 (Windows 8以降じゃないと動かないはず)
                        SetWindowLongW(this->hWebViewWnd, GWL_EXSTYLE, GetWindowLongW(this->hWebViewWnd, GWL_EXSTYLE) | WS_EX_LAYERED | WS_EX_TRANSPARENT);
                        this->webViewController->put_IsVisible(true);
                    }
                });
                // 初期送信のどれかで例外が出てもパケット配送を止めないよう、
                // 可視化直後に読み込み完了として扱う。WM_APP_PACKETは
                // webViewLoadedがfalseの間パケットを捨てるため、ここが
                // 最後にあると初期送信の失敗がBML無反応に直結する。
                this->webViewLoaded = true;
                this->packetQueue.setAccepting(true);
                RunGuarded(this->m_pApp, L"NavigationCompleted/UpdateCaptionState", [this]() {
                    this->UpdateCaptionState(false);
                });
                RunGuarded(this->m_pApp, L"NavigationCompleted/UpdateVolume", [this]() {
                    this->UpdateVolume();
                });
                if (this->proxySession)
                {
                    RunGuarded(this->m_pApp, L"NavigationCompleted/UpdateNetworkState", [this]() {
                        this->UpdateNetworkState();
                    });
                }
                RunGuarded(this->m_pApp, L"NavigationCompleted/UpdateAudioStream", [this]() {
                    this->UpdateAudioStream();
                });
                RunGuarded(this->m_pApp, L"NavigationCompleted/SendIRDID", [this]() {
                    this->SendIRDID();
                });
                RunGuarded(this->m_pApp, L"NavigationCompleted/SendHtml5Config", [this]() {
                    this->SendHtml5Config();
                });
                RunGuarded(this->m_pApp, L"NavigationCompleted/LaunchOneSeg", [this]() {
                    if (this->oneSegWindowIsShown && this->webView)
                    {
                        this->webView->PostWebMessageAsJson(LR"({"type":"launchOneSeg"})");
                    }
                });
                }
                catch (const std::exception& e)
                {
                    LogCaughtException(this->m_pApp, L"NavigationCompleted", e);
                }
                catch (...)
                {
                    LogCaughtUnknownException(this->m_pApp, L"NavigationCompleted");
                }
                return S_OK;
            }).Get(), &token);
            this->Tune();
            return S_OK;
        }).Get());
        return S_OK;
    }).Get());
    if (FAILED(result))
    {
        wchar_t buf[9]{};
        _itow_s(result, buf, 16);

        if (result == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND))
        {
            MessageBoxW(this->m_pApp->GetAppWindow(), (std::wstring(L"WebView2を初期化できませんでした。(CreateCoreWebView2EnvironmentWithOptions)\nWebView2がインストールされていない可能性があります。\nHRESULT = 0x") + buf).c_str(), L"TVTDataBroadcastingHybrid", MB_ICONERROR | MB_OK);
        }
        else
        {
            MessageBoxW(this->m_pApp->GetAppWindow(), (std::wstring(L"WebView2を初期化できませんでした。(CreateCoreWebView2EnvironmentWithOptions)\nHRESULT = 0x") + buf).c_str(), L"TVTDataBroadcastingHybrid", MB_ICONERROR | MB_OK);
        }
        this->m_pApp->EnablePlugin(false);
    }
}

// cors無効コマンドライン引数を追加するなどでWebView2側に任せることも可能ではあるけど融通が利かないためWinHTTPを使う あとバージョン依存の問題があるらしい?
HRESULT CDataBroadcastingWV2::Proxy(ICoreWebView2WebResourceRequestedEventArgs* args, LPCWSTR proxyUrl)
{
    wil::com_ptr<ICoreWebView2WebResourceRequest> request;
    HRESULT hr = args->get_Request(request.put());
    if (FAILED(hr))
    {
        return hr;
    }
    wil::unique_cotaskmem_string method;
    hr = request->get_Method(method.put());
    if (FAILED(hr))
    {
        return hr;
    }
    wil::com_ptr<IStream> content;
    hr = request->get_Content(content.put());
    std::vector<BYTE> contentBuffer;
    ULONG contentSize;
    if (SUCCEEDED(hr) && content)
    {
        // fetchから呼んだ場合CMemStreamなので同期的に取得する
        STATSTG statstg = {};
        hr = content->Stat(&statstg, STATFLAG_NONAME);
        auto size = statstg.cbSize.QuadPart;
        if (SUCCEEDED(hr) && size <= std::numeric_limits<ULONG>::max())
        {
            contentBuffer.resize((ULONG)size);
            content->Read(contentBuffer.data(), (ULONG)size, &contentSize);
            contentBuffer.resize(contentSize);
        }
    }
    wil::com_ptr<ICoreWebView2HttpRequestHeaders> headers;
    hr = request->get_Headers(headers.put());
    if (FAILED(hr))
    {
        return hr;
    }
    wil::com_ptr<ICoreWebView2HttpHeadersCollectionIterator> iterator;
    hr = headers->GetIterator(iterator.put());
    if (FAILED(hr))
    {
        return hr;
    }
    BOOL hasCurrent = false;
    std::vector<std::pair<wil::unique_cotaskmem_string, wil::unique_cotaskmem_string>> headersCo;
    std::vector<std::pair<LPCWSTR, LPCWSTR>> headersPtr
    {
        { L"Pragma", L"no-cache" },
        { L"Accept-Language", L"ja" },
    };
    while (SUCCEEDED(iterator->get_HasCurrentHeader(&hasCurrent)) && hasCurrent)
    {
        wil::unique_cotaskmem_string name;
        wil::unique_cotaskmem_string value;
        if (SUCCEEDED(iterator->GetCurrentHeader(name.put(), value.put())))
        {
            if (!_wcsicmp(name.get(), L"if-modified-since") || !_wcsicmp(name.get(), L"cache-control") || !_wcsicmp(name.get(), L"content-type"))
            {
                headersPtr.push_back({ name.get(), value.get() });
                headersCo.push_back({ std::move(name), std::move(value) });
            }
            BOOL hasNext;
            if (FAILED(iterator->MoveNext(&hasNext)))
            {
                break;
            }
        }
    }
    wil::com_ptr<ICoreWebView2Deferral> deferral;
    args->GetDeferral(deferral.put());
    std::wstring diagMethod = method.get() ? method.get() : L"";
    std::wstring diagUrl = DiagStripUrl(proxyUrl);
    this->DiagLog(L"proxy", L"request " + diagMethod + L" " + diagUrl);
    DWORD startError = 0;
    const wchar_t* startStage = L"";
    if (!ProxyRequest::RequestAsync(*this->proxySession.get(), proxyUrl, method.get(), std::move(contentBuffer), headersPtr, [this, deferral, diagMethod, diagUrl](DWORD error) -> void
    {
        // error (DNS/接続/TLS等の失敗。WinHTTPエラーコード付き)
        this->DiagLog(L"proxy", L"error " + diagMethod + L" " + diagUrl
            + L" winhttpError=" + std::to_wstring(error));
        deferral->Complete();
    }, [this, args = wil::com_ptr<ICoreWebView2WebResourceRequestedEventArgs>(args), deferral, diagMethod, diagUrl](DWORD statusCode, LPCWSTR statusCodeText, LPCWSTR headers, size_t contentLength, BYTE* content) -> void
    {
        this->DiagLog(L"proxy", L"response " + diagMethod + L" " + diagUrl
            + L" status=" + std::to_wstring(statusCode)
            + L" bytes=" + std::to_wstring(contentLength));
        if (this->hMessageWnd)
        {
            auto response = new DeferralResponse
            {
                deferral,
                args,
                statusCode,
                std::wstring(statusCodeText),
                std::wstring(headers),
                std::vector<BYTE>(content, content + contentLength),
            };
            PostMessageW(this->hMessageWnd, WM_APP_RESPONSE, 0, (LPARAM)response);
        }
        else
        {
            deferral->Complete();
        }
        return;
    }, &startError, &startStage))
    {
        this->DiagLog(L"proxy", L"request-start-failed " + diagMethod + L" " + diagUrl
            + L" stage=" + startStage
            + L" winhttpError=" + std::to_wstring(startError));
        deferral->Complete();
    }
    else if (startStage && startStage[0])
    {
        this->DiagLog(L"proxy", L"request-started-with-warning " + diagMethod + L" " + diagUrl
            + L" stage=" + startStage
            + L" winhttpError=" + std::to_wstring(startError));
    }
    return S_OK;
}

void CDataBroadcastingWV2::ResizeVideoWindow()
{
    if (this->invisible || this->oneSegWindowIsShown)
    {
        this->RestoreVideoWindow();
    }
    else
    {
        if (this->videoRect.right - this->videoRect.left && this->videoRect.bottom - this->videoRect.top)
        {
            if (this->vmr9Renderer)
            {
                auto vmr9WindowlessControl = this->vmr9Renderer.query<IVMRWindowlessControl9>();
                vmr9WindowlessControl->SetVideoPosition(nullptr, &this->videoRect);
            }
            else if (this->vmr7Renderer)
            {
                auto vmr7WindowlessControl = this->vmr7Renderer.query<IVMRWindowlessControl>();
                vmr7WindowlessControl->SetVideoPosition(nullptr, &this->videoRect);
            }
            else if (this->basicVideo || this->ProbeRendererBasicVideo())
            {
                // IBasicVideoの座標は動画ウィンドウ基準
                // TVTestは動画ウィンドウ自体をアスペクト比に合わせてコンテナ内に配置していることがある (MPC Video Renderer等)
                POINT offset{};
                if ((!this->hVideoWnd || !IsWindow(this->hVideoWnd)) && this->hContainerWnd)
                {
                    // フィルタグラフ構築時には動画ウィンドウがまだ作られていないことがある
                    this->hVideoWnd = FindWindowExW(this->hContainerWnd, nullptr, L"LibISDB MPCVR Video Window", nullptr);
                    if (!this->hVideoWnd)
                    {
                        this->hVideoWnd = FindWindowExW(this->hContainerWnd, nullptr, L"LibISDB EVR Video Window", nullptr);
                    }
                }
                if (this->hVideoWnd && IsWindow(this->hVideoWnd) && this->hContainerWnd)
                {
                    MapWindowPoints(this->hVideoWnd, this->hContainerWnd, &offset, 1);
                }
                this->basicVideo->SetDestinationPosition(this->videoRect.left - offset.x, this->videoRect.top - offset.y, this->videoRect.right - this->videoRect.left, this->videoRect.bottom - this->videoRect.top);

            }
            else
            {
                RECT rect;
                if (GetClientRect(this->hVideoWnd, &rect))
                {
                    if (memcmp(&rect, &this->videoRect, sizeof(rect)))
                    {
                        this->videoWndMoved = true;
                        SetWindowPos(this->hVideoWnd, HWND_BOTTOM, this->videoRect.left, this->videoRect.top, this->videoRect.right - this->videoRect.left, this->videoRect.bottom - this->videoRect.top, SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
                    }
                }
            }
        }
    }
}

void CDataBroadcastingWV2::Disable(bool finalize)
{
    // 後始末は段階ごとに例外分離する。途中の1つが失敗しても
    // StreamCallback解除・ウィンドウ破棄・proxySession解放など
    // 後段を必ず実行する。
    auto guarded = [this](const wchar_t* where, auto&& func) {
        RunGuarded(this->m_pApp, where, func);
    };
    // 生成中・遷移中のHTML5コールバックを世代トークンで無効化する。
    this->BumpHtml5Generation();
    this->html5StopRequested = true;
    guarded(L"Disable/BmlNativeRenderer", [this]() { this->bmlNativeRenderer.reset(); });
    guarded(L"Disable/StopCompanion", [this]() { this->StopCompanion(); });
    this->cardIdPolling = false;
    // カードID読み取りスレッドを終了させる (hMessageWnd破棄より前)
    guarded(L"Disable/JoinCardIdThread", [this]() {
        if (this->cardIdThread.joinable())
        {
            this->cardIdThread.join();
        }
    });
    guarded(L"Disable/JoinEdcbDispatchThread", [this]() {
        if (this->edcbDispatchThread.joinable())
        {
            this->edcbDispatchThread.join();
        }
    });
    guarded(L"Disable/CardIdStartedReset", [this]() {
        std::lock_guard<std::mutex> lock(this->cardIdMutex);
        if (this->cardId.empty())
        {
            // 読み取れなかった場合は次回の有効化で再試行する
            this->cardIdStarted = false;
        }
    });
    guarded(L"Disable/RestoreMainAudio", [this]() { this->RestoreMainAudio(); });
    guarded(L"Disable/RestoreVideoWindow", [this]() { this->RestoreVideoWindow(); });
    guarded(L"Disable/RemoveStreamCallback", [this, finalize]() {
        if (this->m_pApp)
        {
            m_pApp->SetStreamCallback(TVTest::STREAM_CALLBACK_REMOVE, StreamCallback, this);
            if (!finalize)
            {
                m_pApp->SetWindowMessageCallback(nullptr, this);
            }
        }
    });
    guarded(L"Disable/ResetRootCertDiag", [this]() { this->ResetRootCertDiagState(); });
    guarded(L"Disable/StopBmlSaveWorker", [this]() { this->StopBmlSaveWorker(); });
    this->oneSegWindow = nullptr;
    guarded(L"Disable/DestroyRemoteWindow", [this]() {
        if (this->hRemoteWnd)
        {
            auto hWnd = this->hRemoteWnd;
            this->hRemoteWnd = nullptr;
            DestroyWindow(hWnd);
        }
    });
    guarded(L"Disable/CloseHtml5WebView", [this]() {
        if (this->html5WebView)
        {
            this->html5WebView->Stop();
            this->html5WebView.reset();
        }
        if (this->html5Controller)
        {
            this->html5Controller->Close();
            this->html5Controller.reset();
        }
    });
    // 例外で閉じ切れなかった場合も参照は残さない (次回有効化で再生成する)
    this->html5WebView.reset();
    this->html5Controller.reset();
    this->hHtml5WebViewWnd = nullptr;
    this->html5Active = false;
    this->html5Creating = false;
    this->html5Layered = false;
    guarded(L"Disable/CloseWebView", [this]() {
        if (this->webView)
        {
            this->webView->Stop();
            this->webView.reset();
        }
        if (this->webViewController)
        {
            this->webViewController->Close();
            this->webViewController.reset();
        }
    });
    this->webView.reset();
    this->webViewController.reset();
    guarded(L"Disable/ResetWebViewEnvironment", [this]() {
        this->webViewEnvironment.reset();
    });
    this->webViewEnvironment.reset();
    this->webViewLoaded = false;
    this->packetQueue.setAccepting(false);
    guarded(L"Disable/DeleteWebView2Profile", [this]() {
        if (this->pendingWebView2ProfileDelete)
        {
            // 「すべて削除」で予約されたWebView2プロファイル削除。
            // コントローラ・環境を閉じた後でなければ削除できない。
            this->pendingWebView2ProfileDelete = false;
            std::error_code ec;
            auto removed = std::filesystem::remove_all(this->webView2DataDirectory, ec);
            if (ec)
            {
                this->m_pApp->AddLog((L"WebView2プロファイルを削除できませんでした: " + this->webView2DataDirectory).c_str(), TVTest::LOG_TYPE_WARNING);
            }
            else
            {
                this->m_pApp->AddLog((L"WebView2プロファイルを削除しました (" + std::to_wstring(removed) + L" 件)。").c_str(), TVTest::LOG_TYPE_INFORMATION);
            }
        }
    });
    guarded(L"Disable/ClearPacketQueue", [this]() { this->packetQueue.clear(); });
    guarded(L"Disable/DestroyMessageWindow", [this]() {
        if (this->hMessageWnd)
        {
            auto hWnd = this->hMessageWnd;
            this->hMessageWnd = nullptr;
            DestroyWindow(hWnd);
        }
    });
    this->hMessageWnd = nullptr;
    guarded(L"Disable/ReleaseProxySession", [this]() { this->proxySession = nullptr; });
    this->proxySession = nullptr;
    guarded(L"Disable/ReleaseInputDialog", [this]() { this->inputDialog = nullptr; });
    this->inputDialog = nullptr;
    if (finalize)
    {
        guarded(L"Disable/DestroyPanel", [this]() {
            if (this->hPanelWnd)
            {
                auto hWnd = this->hPanelWnd;
                this->hPanelWnd = nullptr;
                DestroyWindow(hWnd);
            }
            if (this->hbrPanelBack)
            {
                DeleteObject(this->hbrPanelBack);
                this->hbrPanelBack = nullptr;
            }
            for (size_t i = 0; i < _countof(this->hbrBRGYBacks); i++)
            {
                if (this->hbrBRGYBacks[i])
                {
                    DeleteObject(this->hbrBRGYBacks[i]);
                    this->hbrBRGYBacks[i] = nullptr;
                }
            }
            if (this->hPanelFont)
            {
                DeleteObject(this->hPanelFont);
                this->hPanelFont = nullptr;
            }
        });
    }
}

void CDataBroadcastingWV2::CreateMessageWindow()
{
    if (this->hMessageWnd != nullptr)
    {
        return;
    }
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.lpfnWndProc = MessageWndProc;
    wc.hInstance = g_hinstDLL;
    wc.lpszClassName = L"TVTDataBroadcastingHybrid Message Window";
    RegisterClassExW(&wc);
    this->hMessageWnd = CreateWindowExW(0, L"TVTDataBroadcastingHybrid Message Window", L"TVTDataBroadcastingHybrid Message Window", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
    SetWindowLongPtrW(this->hMessageWnd, GWLP_USERDATA, (LONG_PTR)this);
}

bool CDataBroadcastingWV2::OnPluginEnable(bool fEnable)
{
    try
    {
    this->status = {};
    if (fEnable)
    {
        this->CreateMessageWindow();
        if (!this->GetIniItem(L"DisableRemoteControl", 0))
        {
            this->ShowRemoteControlDialog();
        }
        this->sdttNoticeEnabled = BroadcastSettings::ParseBroadcastBool(
            this->GetIniItem(L"SdttNotice", L"1"), true);
        this->RefreshHtml5DebugCache();
        this->ResetRootCertDiagState();
        m_pApp->SetStreamCallback(0, StreamCallback, this);
        m_pApp->SetWindowMessageCallback(WindowMessageCallback, this);
        if (this->useTVTestVolume)
        {
            this->OnVolumeChange(this->m_pApp->GetVolume(), this->m_pApp->GetMute());
        }
        this->html5StopRequested = false;
        this->captionExistent = false;
        if (this->GetIniItem(L"Html5EventMask", 0xffff) != this->GetHtml5EventMask())
        {
            this->m_pApp->AddLog(L"Html5EventMaskが範囲外のため、16bitに丸めて使います。", TVTest::LOG_TYPE_WARNING);
        }
        // 以降は順序を保ったまま1ステップずつ例外分離する。途中の
        // どれかが失敗しても、タイマー開始やproxySession生成など
        // 後段の必須処理を飛ばさない。
        RunGuarded(this->m_pApp, L"OnPluginEnable/InitWebView2", [this]() {
            InitWebView2();
        });
        // カードIDの読み取りを先に(別スレッドで)開始しておく
        RunGuarded(this->m_pApp, L"OnPluginEnable/StartReadCardIdAsync", [this]() {
            this->StartReadCardIdAsync();
        });
        RunGuarded(this->m_pApp, L"OnPluginEnable/LoadReservations", [this]() {
            this->LoadReservations();
        });
        RunGuarded(this->m_pApp, L"OnPluginEnable/EnsureDrcsCacheDirectory", [this]() {
            this->EnsureDrcsCacheDirectory();
        });
        // DIAL用UDNは固定文字列にせず、永続化した一意な値を用意する
        // (inl側のdescription.xml/USNがこれを参照する前提)。
        RunGuarded(this->m_pApp, L"OnPluginEnable/GetOrCreateCompanionUdn", [this]() {
            if (this->GetIniItem(L"CompanionPort", 0) > 0)
            {
                this->GetOrCreateCompanionUdn();
            }
        });
        RunGuarded(this->m_pApp, L"OnPluginEnable/StartCompanion", [this]() {
            this->StartCompanion();
        });
        RunGuarded(this->m_pApp, L"OnPluginEnable/SetTimer", [this]() {
            SetTimer(this->hMessageWnd, IDT_RESIZE, 1000, nullptr);
        });
        RunGuarded(this->m_pApp, L"OnPluginEnable/EnablePanelButtons", [this]() {
            this->EnablePanelButtons(true);
        });
        RunGuarded(this->m_pApp, L"OnPluginEnable/CreateProxySession", [this]() {
            if (this->GetIniItem(L"EnableNetwork", 0))
            {
                this->proxySession = std::unique_ptr<ProxySession>(new ProxySession());
                // TLS失敗等の詳細診断 (Html5Debug時のみdebug.logへ)。
                // DiagLog側で有効判定するので常時設定してよい。
                this->proxySession->SetDiagLogger([this](const std::wstring& text) {
                    this->DiagLog(L"proxy", text);
                });
            }
        });
    }
    else
    {
        RunGuarded(this->m_pApp, L"OnPluginDisable/EnablePanelButtons", [this]() {
            this->EnablePanelButtons(false);
        });
        RunGuarded(this->m_pApp, L"OnPluginDisable/Disable", [this]() {
            this->Disable(false);
        });
    }
    return true;
    }
    catch (const std::exception& e)
    {
        LogCaughtException(this->m_pApp, L"OnPluginEnable", e);
    }
    catch (...)
    {
        LogCaughtUnknownException(this->m_pApp, L"OnPluginEnable");
    }
    return true;
}

// 挿入中のB-CASカードからカードIDを読み取る
// STD-B25 初期設定条件コマンド (90 30 00 00 00) の応答:
//   オフセット6-7: CA_system_id (B-CASは0x0005)
//   オフセット8-13: カードID (6バイト, ビッグエンディアン)
// getIRDID(5)が返すべき値 = カードIDを16進12桁で表記したもの
std::string CDataBroadcastingWV2::ReadBCASCardID()
{
    SCARDCONTEXT context = 0;
    if (SCardEstablishContext(SCARD_SCOPE_USER, nullptr, nullptr, &context) != SCARD_S_SUCCESS)
    {
        return {};
    }
    std::string result;
    DWORD readersLen = SCARD_AUTOALLOCATE;
    LPWSTR readers = nullptr;
    if (SCardListReadersW(context, nullptr, reinterpret_cast<LPWSTR>(&readers), &readersLen) == SCARD_S_SUCCESS && readers)
    {
        for (LPWSTR reader = readers; *reader; reader += wcslen(reader) + 1)
        {
            SCARDHANDLE card = 0;
            DWORD protocol = 0;
            if (SCardConnectW(context, reader, SCARD_SHARE_SHARED, SCARD_PROTOCOL_T1 | SCARD_PROTOCOL_T0, &card, &protocol) != SCARD_S_SUCCESS)
            {
                continue;
            }
            BYTE command[] = { 0x90, 0x30, 0x00, 0x00, 0x00 };
            BYTE recv[258] = {};
            DWORD recvLen = sizeof(recv);
            // SCARD_PCI_T0 / SCARD_PCI_T1 マクロは winscard.dll の g_rgSCardT0Pci /
            // g_rgSCardT1Pci をデータとしてインポートする。環境によっては winscard.dll が
            // これらの変数をエクスポートしておらず、暗黙リンクに失敗してプラグイン自体が
            // ロードできなくなる。そのため PCI 構造体をローカルで構築してデータインポートを避ける。
            static const SCARD_IO_REQUEST ioRequestT0 = { SCARD_PROTOCOL_T0, sizeof(SCARD_IO_REQUEST) };
            static const SCARD_IO_REQUEST ioRequestT1 = { SCARD_PROTOCOL_T1, sizeof(SCARD_IO_REQUEST) };
            LPCSCARD_IO_REQUEST pci = (protocol == SCARD_PROTOCOL_T0) ? &ioRequestT0 : &ioRequestT1;
            bool transmitted = SCardTransmit(card, pci, command, sizeof(command), nullptr, recv, &recvLen) == SCARD_S_SUCCESS;
            if (transmitted && recvLen >= 8)
            {
                // CA_system_idはhasCapability("CASystem")等の判定材料として保持する
                // (識別子のみ。鍵・復号には触れない)。
                this->caSystemId = (recv[6] << 8) | recv[7];
            }
            if (transmitted && recvLen >= 14)
            {
                // 種別はCA_system_idそのもの。5以外に応答するカードも拾う
                // (識別子のみで鍵・復号には触れない)
                char buf[16];
                sprintf_s(buf, "%02x%02x%02x%02x%02x%02x", recv[8], recv[9], recv[10], recv[11], recv[12], recv[13]);
                result = buf;
                SCardDisconnect(card, SCARD_LEAVE_CARD);
                break;
            }
            SCardDisconnect(card, SCARD_LEAVE_CARD);
        }
        SCardFreeMemory(context, readers);
    }
    SCardReleaseContext(context);
    return result;
}

// カードIDの読み取りを開始する (一度だけ)
// スマートカードI/Oはカードが使用中だとブロックしうるため、UIスレッドでは行わず別スレッドで読む
void CDataBroadcastingWV2::StartReadCardIdAsync()
{
    if (!this->hMessageWnd)
    {
        return;
    }
    if (this->cardIdStarted.exchange(true))
    {
        return;
    }
    try
    {
        // iniのCardIDはフォールバック。実カードが読めたらそちらを優先する
        auto iniCardId = wstrToUTF8String(this->GetIniItem(L"CardID", L"").c_str());
        if (!iniCardId.empty())
        {
            std::lock_guard<std::mutex> lock(this->cardIdMutex);
            if (this->cardId.empty())
            {
                this->cardId = iniCardId;
            }
        }
        this->cardIdPolling = true;
        this->cardIdThread = std::thread([this, iniCardId]() {
            std::string previous;
            bool first = true;
            while (this->cardIdPolling)
            {
                // 1回の読み取り失敗でスレッドごと死なないよう分離する
                RunGuarded(this->m_pApp, L"CardIdThread/Read", [this, &iniCardId, &previous, &first]() {
                    auto id = this->ReadBCASCardID();
                    if (id.empty())
                    {
                        // 実カードが無い間はiniフォールバックを保持する
                        id = iniCardId;
                    }
                    if (first || id != previous)
                    {
                        {
                            std::lock_guard<std::mutex> lock(this->cardIdMutex);
                            this->cardId = id;
                        }
                        if (this->hMessageWnd)
                        {
                            PostMessageW(this->hMessageWnd, WM_APP_IRDID, 0, 0);
                        }
                        previous = id;
                        first = false;
                    }
                });
                for (int i = 0; i < 20 && this->cardIdPolling; i++)
                {
                    Sleep(100);
                }
            }
        });
    }
    catch (const std::exception& e)
    {
        // 開始できなかった場合は次回呼び出しで再試行できる状態に戻す
        this->cardIdPolling = false;
        this->cardIdStarted = false;
        LogCaughtException(this->m_pApp, L"StartReadCardIdAsync", e);
    }
    catch (...)
    {
        this->cardIdPolling = false;
        this->cardIdStarted = false;
        LogCaughtUnknownException(this->m_pApp, L"StartReadCardIdAsync");
    }
}

// 現在キャッシュされているカードIDをBML(WebView#1)へ送る (非ブロッキング)
void CDataBroadcastingWV2::PostIRDID()
{
    std::string id;
    {
        std::lock_guard<std::mutex> lock(this->cardIdMutex);
        id = this->cardId;
    }
    nlohmann::json msg{
        { "type", "irdid" },
        { "value", id.empty() ? nlohmann::json(nullptr) : nlohmann::json(id) },
    };
    if (this->webView)
    {
        this->webView->PostWebMessageAsJson(utf8StrToWString(SafeJsonDump(msg).c_str()).c_str());
    }
    this->PostToHtml5({
        { "type", "deviceIdentifier" },
        { "identifierType", this->caSystemId.load() >= 0 ? this->caSystemId.load() : 5 },
        { "value", id.empty() ? nlohmann::json(nullptr) : nlohmann::json(id) },
        { "connected", !id.empty() },
    });
}

void CDataBroadcastingWV2::SendIRDID()
{
    this->StartReadCardIdAsync();
    this->PostIRDID();
}

void CDataBroadcastingWV2::Tune()
{
    if (this->webView && this->currentService.ServiceID)
    {
        this->status = {};
        wil::unique_cotaskmem_string source;
        if (SUCCEEDED(this->webView->get_Source(source.put())))
        {
            std::wstring baseUrl(L"https://TVTDataBroadcastingHybrid.invalid/TVTDataBroadcastingHybrid.html?serviceId=");
            baseUrl += std::to_wstring(this->currentService.ServiceID);
            baseUrl += L"&networkId=";
            baseUrl += std::to_wstring(this->currentChannel.NetworkID);
            // FontAssignmentMode: split (既定、書体を使い分ける) / shared (1書体共通)
            // / pair (角は別、丸と太丸は丸共用)
            // フォントはBMLブラウザ生成時に決まるため、起動URLで渡す
            baseUrl += L"&fontAssignment=";
            baseUrl += BroadcastSettings::NormalizeFontAssignmentMode(this->GetIniItem(L"FontAssignmentMode", L"split"));
            if (_wcsicmp(source.get(), baseUrl.c_str()))
            {
                // 選局し直した場合は手動終了の抑止を持ち越さない。
                this->ClearHtml5AutoStartSuppression();
                if (this->html5Active)
                {
                    this->StopHtml5(false);
                }
                this->oneSegWindow = nullptr;
                this->RestoreVideoWindow();
                this->webView->Navigate(baseUrl.c_str());
                this->usedKey.basic = true;
                this->usedKey.dataButton = true;
                this->usedKey.numericTuning = false;
            }
        }
    }
}

LRESULT CALLBACK CDataBroadcastingWV2::EventCallback(UINT Event, LPARAM lParam1, LPARAM lParam2, void* pClientData)
{
    CDataBroadcastingWV2* pThis = static_cast<CDataBroadcastingWV2*>(pClientData);
    return pThis->HandleEvent(Event, lParam1, lParam2, pClientData);
}

bool CDataBroadcastingWV2::OnStatusItemDraw(TVTest::StatusItemDrawInfo* pInfo)
{
    std::wstring statusItem;
    if ((pInfo->Flags & TVTest::STATUS_ITEM_DRAW_FLAG_PREVIEW) == 0)
    {
        if (this->status.receiving)
        {
            statusItem += L"データ取得中...";
        }
        statusItem += this->status.url;
        if (this->status.loading)
        {
            statusItem += L"を読み込み中...";
        }
    }
    else
    {
        statusItem = L"データ取得中...";
    }
    this->m_pApp->ThemeDrawText(pInfo->pszStyle, pInfo->hdc, statusItem.c_str(),
        pInfo->DrawRect,
        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS,
        pInfo->Color);

    return true;
}

bool CDataBroadcastingWV2::OnFullscreenChange(bool fFullscreen)
{
    if (this->hContainerWnd && this->hMessageWnd)
    {
        this->inputDialog = nullptr;
#if 0
        if (!this->invisible)
        {
            // 無理やり動画ウィンドウを移動させている都合上リサイズ時に位置大きさが初期化されてしまうので一時的に非表示にさせる
            SetWindowPos(this->hVideoWnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_HIDEWINDOW);
        }
#endif
        // 実際に動画ウィンドウの大きさが変わるのはメッセージ処理後なのでPostMessageでやり過ごす
        PostMessageW(this->hMessageWnd, WM_APP_RESIZE, 0, 0);
    }
    return true;
}

void CDataBroadcastingWV2::UpdateCaptionState(bool showIndicator)
{
    nlohmann::json msg{
        { "type", "caption" },
        { "enable", this->caption },
        { "showIndicator", showIndicator },
        // 追加フィールド (後方互換)。字幕が存在するかどうか。
        { "existent", this->captionExistent },
        // HTML5表示中かどうか。BML字幕を重ねてよいかの判定材料。
        { "html5Active", this->html5Active },
        // 字幕まわりの受信機設定 (ini)。字幕言語の選択自体は
        // ブラウザ側の字幕描画で行う。
        { "captionLanguage", wstrToUTF8String(BroadcastSettings::NormalizeCaptionLanguage(this->GetIniItem(L"CaptionLanguage", L"ja")).c_str()) },
        { "captionAudioMode", wstrToUTF8String(BroadcastSettings::NormalizeCaptionAudioMode(this->GetIniItem(L"CaptionAudioMode", L"main")).c_str()) },
        { "audioGuide", BroadcastSettings::ParseBroadcastBool(this->GetIniItem(L"AudioGuide", L"0"), false) },
        { "accessibilityCaptionScale", BroadcastSettings::ParseAccessibilityCaptionScale(this->GetIniItem(L"AccessibilityCaptionScale", L"100")) },
        { "accessibilityHighContrast", BroadcastSettings::ParseBroadcastBool(this->GetIniItem(L"AccessibilityHighContrast", L"0"), false) },
    };
    if (this->webView)
    {
        std::stringstream ss;
        ss << SafeJsonDump(msg);
        auto wjson = utf8StrToWString(ss.str().c_str());
        this->webView->PostWebMessageAsJson(wjson.c_str());
    }
    // HTML5表示中も字幕ON/OFFをHTML5側へ伝える (従来はBML側のみで、
    // HTML5表示中は字幕切替が届かなかった)。
    this->PostToHtml5(msg);
}

void CDataBroadcastingWV2::UpdateVolume()
{
    if (!this->webView)
    {
        return;
    }
    nlohmann::json msg{ { "type", "volume" }, { "value", this->useTVTestVolume ? this->currentVolume / (double)MAX_VOLUME : 1.0 } };
    std::stringstream ss;
    ss << SafeJsonDump(msg);
    auto wjson = utf8StrToWString(ss.str().c_str());
    this->webView->PostWebMessageAsJson(wjson.c_str());
}

void CDataBroadcastingWV2::SetCaptionState(bool enable)
{
    this->caption = enable;
    if (this->hRemoteWnd)
    {
        SendDlgItemMessageW(this->hRemoteWnd, IDC_TOGGLE_CAPTION, BM_SETCHECK, this->caption ? BST_CHECKED : BST_UNCHECKED, 0);
    }
    if (this->hPanelWnd)
    {
        SendDlgItemMessageW(this->hPanelWnd, IDC_TOGGLE_CAPTION, BM_SETCHECK, this->caption ? BST_CHECKED : BST_UNCHECKED, 0);
    }
    this->UpdateCaptionState(true);
}

void CDataBroadcastingWV2::UpdateNetworkToggleButton(HWND hWnd)
{
    auto label = this->enableNetwork ? L"通信機能を無効化" : L"通信機能を有効化";
    SetDlgItemTextW(hWnd, IDC_TOGGLE_NETWORK, label);
}

void CDataBroadcastingWV2::SetNetworkState(bool enable)
{
    this->enableNetwork = enable;
    if (this->hRemoteWnd)
    {
        this->UpdateNetworkToggleButton(this->hRemoteWnd);
    }
    if (this->hPanelWnd)
    {
        this->UpdateNetworkToggleButton(this->hPanelWnd);
    }
    this->UpdateNetworkState();
}

void CDataBroadcastingWV2::UpdateNetworkState()
{
    this->DiagLog(L"network", L"UpdateNetworkState enableNetwork=" + std::to_wstring(this->enableNetwork ? 1 : 0)
        + L" proxySession=" + std::to_wstring(this->proxySession ? 1 : 0)
        + L" webView=" + std::to_wstring(this->webView ? 1 : 0));
    if (!this->webView)
    {
        return;
    }
    nlohmann::json msg{ { "type", "enableNetwork" }, { "enable", this->enableNetwork } };
    std::stringstream ss;
    ss << SafeJsonDump(msg);
    auto wjson = utf8StrToWString(ss.str().c_str());
    this->webView->PostWebMessageAsJson(wjson.c_str());
}

enum class UsedKeyType
{
    Unused,
    Basic,
    DataButton,
    NumericTuning,
    Special1,
    Special2,
};

struct CommandInfo
{
    int keyCode;
    UsedKeyType usedKeyType;
    LPCWSTR commandName;
};

static std::unordered_map<int, CommandInfo> commandList
{
    { IDC_KEY_UP, { 1, UsedKeyType::Basic } },
    { IDC_KEY_DOWN, { 2, UsedKeyType::Basic } },
    { IDC_KEY_LEFT, { 3, UsedKeyType::Basic } },
    { IDC_KEY_RIGHT, { 4, UsedKeyType::Basic } },
    { IDC_KEY_ENTER, { 18, UsedKeyType::Basic } },
    { IDC_KEY_BACK, { 19, UsedKeyType::Basic } },
    { IDC_KEY_BLUE, { 21, UsedKeyType::DataButton } },
    { IDC_KEY_RED, { 22, UsedKeyType::DataButton } },
    { IDC_KEY_GREEN, { 23, UsedKeyType::DataButton } },
    { IDC_KEY_YELLOW, { 24, UsedKeyType::DataButton } },
    { IDC_KEY_0, { 5, UsedKeyType::NumericTuning } },
    { IDC_KEY_1, { 6, UsedKeyType::NumericTuning, L"Channel1" } },
    { IDC_KEY_2, { 7, UsedKeyType::NumericTuning, L"Channel2" } },
    { IDC_KEY_3, { 8, UsedKeyType::NumericTuning, L"Channel3" } },
    { IDC_KEY_4, { 9, UsedKeyType::NumericTuning, L"Channel4" } },
    { IDC_KEY_5, { 10, UsedKeyType::NumericTuning, L"Channel5" } },
    { IDC_KEY_6, { 11, UsedKeyType::NumericTuning, L"Channel6" } },
    { IDC_KEY_7, { 12, UsedKeyType::NumericTuning, L"Channel7" } },
    { IDC_KEY_8, { 13, UsedKeyType::NumericTuning, L"Channel8" } },
    { IDC_KEY_9, { 14, UsedKeyType::NumericTuning, L"Channel9" } },
    { IDC_KEY_10, { 15, UsedKeyType::NumericTuning, L"Channel10" } },
    { IDC_KEY_11, { 16, UsedKeyType::NumericTuning, L"Channel11" } },
    { IDC_KEY_12, { 17, UsedKeyType::NumericTuning, L"Channel12" } },
};

static std::unordered_map<int, CommandInfo> oneSegCommandList
{
    { IDC_KEY_UP, { 1, UsedKeyType::Basic } },
    { IDC_KEY_DOWN, { 2, UsedKeyType::Basic } },
    { IDC_KEY_LEFT, { 3, UsedKeyType::Basic } },
    { IDC_KEY_RIGHT, { 4, UsedKeyType::Basic } },
    { IDC_KEY_ENTER, { 18, UsedKeyType::Basic } },
    { IDC_KEY_BACK, { 19, UsedKeyType::Basic } },
    { IDC_KEY_0, { 5, UsedKeyType::NumericTuning } },
    { IDC_KEY_1, { 6, UsedKeyType::NumericTuning, L"Channel1" } },
    { IDC_KEY_2, { 7, UsedKeyType::NumericTuning, L"Channel2" } },
    { IDC_KEY_3, { 8, UsedKeyType::NumericTuning, L"Channel3" } },
    { IDC_KEY_4, { 9, UsedKeyType::NumericTuning, L"Channel4" } },
    { IDC_KEY_5, { 10, UsedKeyType::NumericTuning, L"Channel5" } },
    { IDC_KEY_6, { 11, UsedKeyType::NumericTuning, L"Channel6" } },
    { IDC_KEY_7, { 12, UsedKeyType::NumericTuning, L"Channel7" } },
    { IDC_KEY_8, { 13, UsedKeyType::NumericTuning, L"Channel8" } },
    { IDC_KEY_9, { 14, UsedKeyType::NumericTuning, L"Channel9" } },
    { IDC_KEY_10, { 101, UsedKeyType::Special1, L"Channel10" } },
    { IDC_KEY_11, { 16, UsedKeyType::Unused, L"Channel11" } },
    { IDC_KEY_12, { 102, UsedKeyType::Special1, L"Channel12" } },
};

void CDataBroadcastingWV2::ShowRemoteControlDialog()
{
    if (!this->hRemoteWnd)
    {
        TVTest::ShowDialogInfo Info = {};
        Info.Size = sizeof(Info);

        Info.Flags = TVTest::SHOW_DIALOG_FLAG_MODELESS;
        Info.hinst = g_hinstDLL;
        Info.pszTemplate = MAKEINTRESOURCE(IDD_REMOTE_CONTROL);
        Info.pMessageFunc = RemoteControlDlgProc;
        Info.pClientData = this;
        Info.hwndOwner = this->m_pApp->GetAppWindow();

        if ((HWND)this->m_pApp->ShowDialog(&Info) != nullptr && this->hRemoteWnd != nullptr)
        {
            ShowWindow(this->hRemoteWnd, SW_SHOW);
        }
    }
}

bool CDataBroadcastingWV2::OnCommand(int ID)
{
    if (this->m_pApp->IsPluginEnabled())
    {
        switch (ID)
        {
        case IDC_SHOW_REMOTE_CONTROL:
        {
            this->ShowRemoteControlDialog();
            return true;
        }
        case IDC_KEY_SETTINGS:
        {
            if (this->m_pApp->GetFullscreen())
            {
                return this->OnPluginSettings(this->GetFullscreenWindow());
            }
            return this->OnPluginSettings(this->m_pApp->GetAppWindow());
        }
        case IDC_TOGGLE_NETWORK:
        {
            this->SetNetworkState(!this->enableNetwork);
            return true;
        }
        case IDC_TOGGLE_CAPTION:
            this->SetCaptionState(!this->caption);
            return true;
        case IDC_ENABLE_CAPTION:
            this->SetCaptionState(true);
            return true;
        case IDC_DISABLE_CAPTION:
            this->SetCaptionState(false);
            return true;
        case IDC_SHOW_CHANNEL_BANNER:
            this->ShowChannelBanner();
            return true;
        case IDC_SHOW_RECOMMENDATIONS:
            this->ShowRecommendations();
            return true;
        case IDC_SHOW_VIEWING_HISTORY:
            this->ShowViewingHistoryList();
            return true;
        case IDC_SHOW_RESERVATIONS:
            this->ShowReservationList();
            return true;
        case IDC_SHOW_RECORDINGS:
            this->ShowRecordingList();
            return true;
        case IDC_SHOW_CS_BOARD:
            this->ShowCsBoard();
            return true;
        }
    }
    if (!this->webView)
    {
        if (ID == IDC_KEY_D_OR_ENABLE_PLUGIN)
        {
            if (!this->m_pApp->IsPluginEnabled())
            {
                this->m_pApp->EnablePlugin(true);
                return true;
            }
        }
        auto command = commandList.find(ID);
        if (command != commandList.end())
        {
            if (command->second.commandName)
            {
                if (this->useTVTestChannelCommand)
                {
                    this->m_pApp->DoCommand(command->second.commandName);
                }
            }
        }
        return false;
    }
    if (ID == IDC_STOP_HTML5)
    {
        // 手動終了。同一アプリのAUTOSTART即再起動を抑止する。
        this->MarkHtml5ManuallyStopped();
        if (this->html5Active)
        {
            this->StopHtml5(true);
        }
        else if (this->html5Creating)
        {
            this->html5StopRequested = true;
            this->BumpHtml5Generation();
        }
        return true;
    }
    {
        // VCRキー: 従来はコマンド自体が無く、HTML5側へ送れなかった。
        const char* vcrName = nullptr;
        switch (ID)
        {
        case IDC_KEY_VCR_PLAY: vcrName = "VK_PLAY"; break;
        case IDC_KEY_VCR_PAUSE: vcrName = "VK_PAUSE"; break;
        case IDC_KEY_VCR_PLAY_PAUSE: vcrName = "VK_PLAY_PAUSE"; break;
        case IDC_KEY_VCR_STOP: vcrName = "VK_STOP"; break;
        case IDC_KEY_VCR_FAST_FWD: vcrName = "VK_FAST_FWD"; break;
        case IDC_KEY_VCR_REWIND: vcrName = "VK_REWIND"; break;
        case IDC_KEY_VCR_TRACK_NEXT: vcrName = "VK_TRACK_NEXT"; break;
        case IDC_KEY_VCR_TRACK_PREV: vcrName = "VK_TRACK_PREV"; break;
        }
        if (vcrName)
        {
            if (this->html5Active && this->html5KeySet.vcr && !this->IsHtml5KeyRefused(vcrName))
            {
                this->PostToHtml5({ { "type", "key" }, { "name", vcrName }, { "action", "press" } });
            }
            return true;
        }
    }
    if (this->html5Active)
    {
        // Html5RefusedKeysに挙がったキーは送らない (握り潰さず、ここで止める)。
        // dボタンだけは終了手段として例外にする。
        const char* vkName = nullptr;
        switch (ID)
        {
        case IDC_KEY_UP: vkName = "VK_UP"; break;
        case IDC_KEY_DOWN: vkName = "VK_DOWN"; break;
        case IDC_KEY_LEFT: vkName = "VK_LEFT"; break;
        case IDC_KEY_RIGHT: vkName = "VK_RIGHT"; break;
        case IDC_KEY_ENTER: vkName = "VK_ENTER"; break;
        case IDC_KEY_BACK: vkName = "VK_BACK"; break;
        case IDC_KEY_RED: vkName = "VK_RED"; break;
        case IDC_KEY_GREEN: vkName = "VK_GREEN"; break;
        case IDC_KEY_YELLOW: vkName = "VK_YELLOW"; break;
        case IDC_KEY_BLUE: vkName = "VK_BLUE"; break;
        case IDC_KEY_0: vkName = "VK_0"; break;
        case IDC_KEY_1: vkName = "VK_1"; break;
        case IDC_KEY_2: vkName = "VK_2"; break;
        case IDC_KEY_3: vkName = "VK_3"; break;
        case IDC_KEY_4: vkName = "VK_4"; break;
        case IDC_KEY_5: vkName = "VK_5"; break;
        case IDC_KEY_6: vkName = "VK_6"; break;
        case IDC_KEY_7: vkName = "VK_7"; break;
        case IDC_KEY_8: vkName = "VK_8"; break;
        case IDC_KEY_9: vkName = "VK_9"; break;
        case IDC_KEY_10: vkName = "VK_10"; break;
        case IDC_KEY_11: vkName = "VK_11"; break;
        case IDC_KEY_12: vkName = "VK_12"; break;
        }
        if (vkName && this->IsHtml5KeyRefused(vkName))
        {
            return true;
        }
    }
    if (this->html5Active && this->OnHtml5Command(ID))
    {
        return true;
    }
    switch (ID)
    {
    case IDC_KEY_D_OR_ENABLE_PLUGIN:
    case IDC_KEY_D:
        if (this->currentServiceIsOneSeg)
        {
            this->CreateOneSegWindow();
            this->webView->PostWebMessageAsJson(LR"({"type":"launchOneSeg"})");
        }
        else
        {
            this->webView->PostWebMessageAsJson(LR"({"type":"key","keyCode":20})");
        }
        break;
    case IDC_KEY_DEVTOOL:
        this->webView->OpenDevToolsWindow();
        break;
    case IDC_KEY_RELOAD:
        this->webView->Reload();
        break;
    case IDC_TASKMANAGER:
    {
        auto webView6 = this->webView.try_query<ICoreWebView2_6>();
        if (webView6)
        {
            webView6->OpenTaskManagerWindow();
        }
        break;
    }
    default:
    {
        auto&& list = this->oneSegWindowIsShown ? oneSegCommandList : commandList;
        auto command = list.find(ID);
        if (command != list.end())
        {
            bool post = false;
            switch (command->second.usedKeyType)
            {
            case UsedKeyType::Basic:
                post = this->usedKey.basic;
                break;
            case UsedKeyType::DataButton:
                post = this->usedKey.dataButton;
                break;
            case UsedKeyType::NumericTuning:
                post = this->usedKey.numericTuning;
                break;
            case UsedKeyType::Special1:
                post = this->usedKey.special1;
                break;
            case UsedKeyType::Special2:
                post = this->usedKey.special2;
                break;
            case UsedKeyType::Unused:
                post = false;
                break;
            }
            if (post)
            {
                nlohmann::json msg{ { "type", "key" }, { "keyCode", command->second.keyCode } };
                std::stringstream ss;
                ss << SafeJsonDump(msg);
                auto wjson = utf8StrToWString(ss.str().c_str());
                this->webView->PostWebMessageAsJson(wjson.c_str());
            }
            else if (command->second.commandName)
            {
                if (this->useTVTestChannelCommand)
                {
                    this->m_pApp->DoCommand(command->second.commandName);
                }
            }
        }
    }
    }
    return true;
}

INT_PTR CALLBACK CDataBroadcastingWV2::RemoteControlDlgProc(HWND hDlg, UINT uMsg, WPARAM wParam, LPARAM lParam, void* pClientData)
{
    CDataBroadcastingWV2* pThis = static_cast<CDataBroadcastingWV2*>(pClientData);
    switch (uMsg) {
    case WM_INITDIALOG:
    {
        pThis->hRemoteWnd = hDlg;
        if (pThis->caption)
        {
            SendDlgItemMessageW(hDlg, IDC_TOGGLE_CAPTION, BM_SETCHECK, BST_CHECKED, 0);
        }
        if (pThis->GetIniItem(L"EnableNetwork", 0))
        {
            SetWindowLongW(GetDlgItem(hDlg, IDC_TOGGLE_NETWORK), GWL_STYLE, GetWindowLongW(GetDlgItem(hDlg, IDC_TOGGLE_NETWORK), GWL_STYLE) | WS_VISIBLE);
            pThis->UpdateNetworkToggleButton(hDlg);
        }
        pThis->UpdateDigitButton();
        return 1;
    }
    case WM_COMMAND:
    {
        if (LOWORD(wParam) == IDC_TOGGLE_CAPTION)
        {
            if (SendMessageW((HWND)lParam, BM_GETCHECK, 0, 0) == BST_CHECKED)
            {
                pThis->OnCommand(IDC_ENABLE_CAPTION);
            }
            else
            {
                pThis->OnCommand(IDC_DISABLE_CAPTION);
            }
        }
        else
        {
            pThis->OnCommand(LOWORD(wParam));
        }
        return 1;
    }
    case WM_CTLCOLORSTATIC:
    {
        static const COLORREF crBRGY[4] = { RGB(0, 114, 214), RGB(201, 0, 0), RGB(27, 135, 0), RGB(227, 178, 0) };
        int id = GetDlgCtrlID((HWND)lParam);
        int i = id == IDC_STATIC_BLUE ? 0 : id == IDC_STATIC_RED ? 1 :
                id == IDC_STATIC_GREEN ? 2 : id == IDC_STATIC_YELLOW ? 3 : -1;
        if (i >= 0)
        {
            // スタティックコントロールの背景色を変える
            SetBkColor((HDC)wParam, crBRGY[i]);
            if (!pThis->hbrBRGYBacks[i])
            {
                pThis->hbrBRGYBacks[i] = CreateSolidBrush(crBRGY[i]);
            }
            return (INT_PTR)pThis->hbrBRGYBacks[i];
        }
        break;
    }
    case WM_CLOSE:
    {
        DestroyWindow(hDlg);
        return 1;
    }
    case WM_DESTROY:
    {
        pThis->hRemoteWnd = nullptr;
        return 1;
    }
    }
    return 0;
}

void CDataBroadcastingWV2::EnablePanelButtons(bool enable)
{
    if (!this->hPanelWnd)
    {
        return;
    }
    struct Args
    {
        bool enable;
        bool useTVTestChannelCommand;
    };
    Args args = { enable, this->useTVTestChannelCommand };
    EnumChildWindows(this->hPanelWnd, [](HWND hWnd, LPARAM lParam) -> BOOL {
        auto args = (Args*)lParam;
        auto id = GetDlgCtrlID(hWnd);
        if (id != IDC_KEY_D_OR_ENABLE_PLUGIN && id != IDC_KEY_SETTINGS)
        {
            if (args->useTVTestChannelCommand)
            {
                auto command = commandList.find(id);
                if (command == commandList.end() || !command->second.commandName)
                {
                    EnableWindow(hWnd, args->enable);
                }
                else
                {
                    EnableWindow(hWnd, true);
                }
            }
            else
            {
                EnableWindow(hWnd, args->enable);
            }
        }
        return true;
    }, (LPARAM)&args);
}

INT_PTR CALLBACK CDataBroadcastingWV2::PanelRemoteControlDlgProc(HWND hDlg, UINT uMsg, WPARAM wParam, LPARAM lParam, void* pClientData)
{
    CDataBroadcastingWV2* pThis = static_cast<CDataBroadcastingWV2*>(pClientData);
    switch (uMsg)
    {
    case WM_INITDIALOG:
    {
        pThis->hPanelWnd = hDlg;
        if (pThis->caption)
        {
            SendDlgItemMessageW(hDlg, IDC_TOGGLE_CAPTION, BM_SETCHECK, BST_CHECKED, 0);
        }
        if (pThis->GetIniItem(L"EnableNetwork", 0))
        {
            SetWindowLongW(GetDlgItem(hDlg, IDC_TOGGLE_NETWORK), GWL_STYLE, GetWindowLongW(GetDlgItem(hDlg, IDC_TOGGLE_NETWORK), GWL_STYLE) | WS_VISIBLE);
            pThis->UpdateNetworkToggleButton(hDlg);
        }
        pThis->panelInitialDpi = GetDpi(hDlg);
        // アイテムの初期位置を記録
        pThis->panelItems.clear();
        EnumChildWindows(hDlg, [](HWND hWnd, LPARAM lParam) -> BOOL {
            RECT rect;
            if (GetWindowRect(hWnd, &rect))
            {
                ((std::vector<std::pair<HWND, RECT>>*)lParam)->emplace_back(hWnd, rect);
            }
            return true;
        }, (LPARAM)&pThis->panelItems);
        SendMessageW(hDlg, WM_APP_ON_PANEL_COLOR_CHANGE, 0, 0);
        SendMessageW(hDlg, WM_APP_ON_PANEL_SIZE, 0, 0);
        return 1;
    }
    case WM_CTLCOLORBTN:
    case WM_CTLCOLORDLG:
        return (INT_PTR)pThis->hbrPanelBack;
    case WM_DESTROY:
    {
        pThis->hPanelWnd = nullptr;
        return 1;
    }
    case WM_SIZE:
    {
        SendMessageW(hDlg, WM_APP_ON_PANEL_SIZE, 0, 0);
        break;
    }
    case WM_APP_ON_PANEL_COLOR_CHANGE:
    {
        COLORREF crBack = pThis->m_pApp->GetColor(L"PanelBack");
        if (pThis->hbrPanelBack)
        {
            DeleteObject(pThis->hbrPanelBack);
        }
        pThis->hbrPanelBack = CreateSolidBrush(crBack);
        if (pThis->m_pApp->GetDarkModeStatus() & TVTest::DARK_MODE_STATUS_PANEL_SUPPORTED)
        {
            // 必要に応じてボタンをダークモードにする
            bool dark = pThis->m_pApp->IsDarkModeColor(crBack);
            pThis->m_pApp->SetWindowDarkMode(hDlg, dark);
            for (const auto& item : pThis->panelItems)
            {
                WCHAR className[100];
                if (GetClassNameW(item.first, className, _countof(className)) && !_wcsicmp(className, L"BUTTON"))
                {
                    pThis->m_pApp->SetWindowDarkMode(item.first, dark);
                }
            }
        }
        InvalidateRect(hDlg, nullptr, TRUE);
        return 0;
    }
    case WM_APP_ON_PANEL_SIZE:
    {
        RECT clientRect;
        if (!pThis->panelItems.empty() && GetClientRect(hDlg, &clientRect))
        {
            // アイテムの縦方向が領域に収まらないときは縮める
            RECT unionRect = pThis->panelItems.front().second;
            for (const auto& item : pThis->panelItems)
            {
                if (GetWindowLongW(item.first, GWL_STYLE) & WS_VISIBLE)
                {
                    RECT rect = unionRect;
                    UnionRect(&unionRect, &rect, &item.second);
                }
            }
            UINT dpi = GetDpi(hDlg);
            double scaleY = (double)clientRect.bottom / MulDiv(unionRect.bottom - unionRect.top, dpi, pThis->panelInitialDpi);
            HDWP hDwp = BeginDeferWindowPos(pThis->panelItems.size());
            scaleY = scaleY < 0.6 ? 0.6 : scaleY < 1 ? scaleY : 1;
            for (const auto& item : pThis->panelItems)
            {
                int x = item.second.left - unionRect.left;
                int y = (int)((item.second.top - unionRect.top) * scaleY);
                int width = item.second.right - item.second.left;
                int height = (int)((item.second.bottom - unionRect.top) * scaleY) - y;
                hDwp = DeferWindowPos(hDwp, item.first, nullptr, MulDiv(x, dpi, pThis->panelInitialDpi), MulDiv(y, dpi, pThis->panelInitialDpi), MulDiv(width, dpi, pThis->panelInitialDpi), MulDiv(height, dpi, pThis->panelInitialDpi), SWP_NOZORDER | SWP_NOACTIVATE);
            }
            EndDeferWindowPos(hDwp);
        }
        return 0;
    }
    case WM_DPICHANGED:
    {
        pThis->SetPanelFont();
        SendMessageW(hDlg, WM_APP_ON_PANEL_SIZE, 0, 0);
        return 0;
    }
    }
    return RemoteControlDlgProc(hDlg, uMsg, wParam, lParam, pClientData);
}

INT_PTR CALLBACK CDataBroadcastingWV2::SettingsDlgProc(HWND hDlg, UINT uMsg, WPARAM wParam, LPARAM lParam, void* pClientData)
{
    CDataBroadcastingWV2* pThis = static_cast<CDataBroadcastingWV2*>(pClientData);
    switch (uMsg) {
    case WM_INITDIALOG:
    {
        if (pThis->GetIniItem(L"DisableRemoteControl", 0))
        {
            SendDlgItemMessageW(hDlg, IDC_CHECK_DISABLE_REMOTECON, BM_SETCHECK, BST_CHECKED, 0);
        }
        if (pThis->GetIniItem(L"AutoEnable", 0))
        {
            SendDlgItemMessageW(hDlg, IDC_CHECK_AUTOENABLE, BM_SETCHECK, BST_CHECKED, 0);
        }
        if (pThis->GetIniItem(L"UseTVTestVolume", 1))
        {
            SendDlgItemMessageW(hDlg, IDC_CHECK_USE_TVTEST_VOLUME, BM_SETCHECK, BST_CHECKED, 0);
        }
        if (pThis->GetIniItem(L"UseTVTestChannelCommand", 1))
        {
            SendDlgItemMessageW(hDlg, IDC_CHECK_USE_TVTEST_CHANNEL_COMMAND, BM_SETCHECK, BST_CHECKED, 0);
        }
        return 1;
    }
    case WM_COMMAND:
    {
        if (LOWORD(wParam) == IDOK || LOWORD(wParam) == IDCANCEL)
        {
            if (LOWORD(wParam) == IDOK)
            {
                auto disableRemoteControl = SendDlgItemMessageW(hDlg, IDC_CHECK_DISABLE_REMOTECON, BM_GETCHECK, 0, 0);
                if (!pThis->SetIniItem(L"DisableRemoteControl", disableRemoteControl ? L"1" : L"0"))
                {
                    MessageBoxW(hDlg, L"設定を保存できませんでした", L"TVTDataBroadcastingHybridの設定", MB_ICONERROR | MB_OK);
                    EndDialog(hDlg, IDCANCEL);
                    return 1;
                }
                auto autoEnable = SendDlgItemMessageW(hDlg, IDC_CHECK_AUTOENABLE, BM_GETCHECK, 0, 0);
                if (!pThis->SetIniItem(L"AutoEnable", autoEnable ? L"1" : L"0"))
                {
                    MessageBoxW(hDlg, L"設定を保存できませんでした", L"TVTDataBroadcastingHybridの設定", MB_ICONERROR | MB_OK);
                    EndDialog(hDlg, IDCANCEL);
                    return 1;
                }
                pThis->useTVTestVolume = SendDlgItemMessageW(hDlg, IDC_CHECK_USE_TVTEST_VOLUME, BM_GETCHECK, 0, 0);
                if (!pThis->SetIniItem(L"UseTVTestVolume", pThis->useTVTestVolume ? L"1" : L"0"))
                {
                    MessageBoxW(hDlg, L"設定を保存できませんでした", L"TVTDataBroadcastingHybridの設定", MB_ICONERROR | MB_OK);
                    EndDialog(hDlg, IDCANCEL);
                    return 1;
                }
                pThis->UpdateVolume();
                pThis->useTVTestChannelCommand = SendDlgItemMessageW(hDlg, IDC_CHECK_USE_TVTEST_CHANNEL_COMMAND, BM_GETCHECK, 0, 0);
                if (!pThis->SetIniItem(L"UseTVTestChannelCommand", pThis->useTVTestChannelCommand ? L"1" : L"0"))
                {
                    MessageBoxW(hDlg, L"設定を保存できませんでした", L"TVTDataBroadcastingHybridの設定", MB_ICONERROR | MB_OK);
                    EndDialog(hDlg, IDCANCEL);
                    return 1;
                }
                pThis->EnablePanelButtons(pThis->m_pApp->IsPluginEnabled());
            }
            EndDialog(hDlg, LOWORD(wParam));
        }
        else if (LOWORD(wParam) == IDC_BUTTON_NVRAM_SETTING)
        {
            if (!pThis->webView)
            {
                MessageBoxW(hDlg, L"プラグインが有効の間のみ郵便番号・保存領域の設定を行えます。", L"TVTDataBroadcastingHybridの設定", MB_ICONERROR | MB_OK);
            }
            else
            {
                TVTest::ShowDialogInfo Info = {};
                Info.Size = sizeof(Info);

                Info.Flags = 0;
                Info.hinst = g_hinstDLL;
                Info.pszTemplate = MAKEINTRESOURCE(IDD_SETTING_NVRAM);
                Info.pMessageFunc = NVRAMSettingsDialog::DlgProc;
                std::unique_ptr< NVRAMSettingsDialog> dialog(new NVRAMSettingsDialog(pThis->webView,
                    [pThis](std::wstring& report) { return pThis->DeleteAllSavedData(report); }));
                Info.pClientData = dialog.get();
                Info.hwndOwner = hDlg;

                pThis->m_pApp->ShowDialog(&Info);
            }
        }
        return 1;
    }
    case WM_CLOSE:
    {
        EndDialog(hDlg, IDCANCEL);
        return 1;
    }
    case WM_DESTROY:
    {
        return 1;
    }
    }
    return 0;
}

bool CDataBroadcastingWV2::OnPluginSettings(HWND hwndOwner)
{
    TVTest::ShowDialogInfo Info = {};
    Info.Size = sizeof(Info);

    Info.Flags = 0;
    Info.hinst = g_hinstDLL;
    Info.pszTemplate = MAKEINTRESOURCE(IDD_SETTING);
    Info.pMessageFunc = SettingsDlgProc;
    Info.pClientData = this;
    Info.hwndOwner = hwndOwner;

    auto result = this->m_pApp->ShowDialog(&Info);
    return result == IDOK;
}

bool CDataBroadcastingWV2::OnColorChange()
{
    if (this->hPanelWnd)
    {
        SendMessageW(this->hPanelWnd, WM_APP_ON_PANEL_COLOR_CHANGE, 0, 0);
    }
    return true;
}

bool CDataBroadcastingWV2::OnPanelItemNotify(TVTest::PanelItemEventInfo* pInfo)
{
    switch (pInfo->Event)
    {
    case TVTest::PANEL_ITEM_EVENT_CREATE:
    {
        auto createEventInfo = CONTAINING_RECORD(pInfo, TVTest::PanelItemCreateEventInfo, EventInfo);
        TVTest::ShowDialogInfo Info = {};
        Info.Size = sizeof(Info);

        Info.Flags = TVTest::SHOW_DIALOG_FLAG_MODELESS;
        Info.hinst = g_hinstDLL;
        Info.pszTemplate = MAKEINTRESOURCE(IDD_REMOTE_CONTROL_PANEL);
        Info.pMessageFunc = PanelRemoteControlDlgProc;
        Info.pClientData = this;
        Info.hwndOwner = createEventInfo->hwndParent;
        // できればこのようにしたいが、親がダイアログでない限りWS_CHILDなダイアログはうまくダークモードにならない
        // auto hWnd = (HWND)this->m_pApp->ShowDialog(&Info);
        // 本体側のダークモード関連の処理と競合するため素のダイアログを使う
        HWND hWnd = CreateDialogParamW(Info.hinst, Info.pszTemplate, Info.hwndOwner,
                                       [](HWND hDlg, UINT uMsg, WPARAM wParam, LPARAM lParam) -> INT_PTR {
            if (uMsg == WM_INITDIALOG)
            {
                SetWindowLongPtrW(hDlg, GWLP_USERDATA, lParam);
            }
            auto pClientData = (void*)GetWindowLongPtrW(hDlg, GWLP_USERDATA);
            return pClientData ? PanelRemoteControlDlgProc(hDlg, uMsg, wParam, lParam, pClientData) : 0;
        }, (LPARAM)Info.pClientData);
        ShowWindow(hWnd, SW_SHOW);
        createEventInfo->hwndItem = hWnd;
        this->EnablePanelButtons(this->m_pApp->IsPluginEnabled());
    }
    [[fallthrough]];
    case TVTest::PANEL_ITEM_EVENT_FONTCHANGED:
    {
        this->SetPanelFont();
        break;
    }
    }
    return true;
}

void CDataBroadcastingWV2::SetPanelFont()
{
    // フォントが大きすぎるとはみ出してしまうのでフォントの大きさに合わせてボタンの大きさを変更すべきではある
    // TVTestがやっているように全部自前で描画して処理するのは大変なのでダイアログで妥協
    if (this->hPanelFont)
    {
        DeleteObject(this->hPanelFont);
    }
    LOGFONTW lf;
    this->m_pApp->GetFont(L"PanelFont", &lf, GetDpi(this->hPanelWnd));
    this->hPanelFont = CreateFontIndirectW(&lf);
    SendMessageW(this->hPanelWnd, WM_SETFONT, (WPARAM)this->hPanelFont, true);
    EnumChildWindows(this->hPanelWnd, [](HWND hWnd, LPARAM lParam) -> BOOL {
        auto hFont = (HFONT)lParam;
        SendMessageW(hWnd, WM_SETFONT, (WPARAM)hFont, 0);
        return true;
    }, (LPARAM)this->hPanelFont);
}

bool CDataBroadcastingWV2::OnVolumeChange(int Volume, bool fMute)
{
    this->currentVolume = fMute ? 0 : Volume;
    this->UpdateVolume();
    return true;
}

void CDataBroadcastingWV2::UpdateAudioStream()
{
    if (this->isPlayingMainAudio)
    {
        this->mainAudio = this->GetSelectedAudio();
    }
    if (!this->webView)
    {
        return;
    }
    nlohmann::json msg{ { "type", "mainAudioStreamChanged" } };
    if (this->mainAudio.componentId.has_value())
    {
        msg["componentId"] = this->mainAudio.componentId.value();
    }
    else if (this->mainAudio.index.has_value())
    {
        auto index = this->mainAudio.index.value();
        msg["index"] = index;
        if (index >= 0 && _countof(this->currentService.AudioPID) > index && this->currentService.NumAudioPIDs > index)
        {
            msg.push_back({ "pid", this->currentService.AudioPID[index] });
        }
    }
    else
    {
        return;
    }
    if (this->mainAudio.getChannelId().has_value())
    {
        msg["channelId"] = this->mainAudio.getChannelId().value();
    }
    std::stringstream ss;
    ss << SafeJsonDump(msg);
    auto wjson = utf8StrToWString(ss.str().c_str());
    this->webView->PostWebMessageAsJson(wjson.c_str());
}

// Index=1からサービスを変更したとしてもOnAudioStreamChangeは呼ばれない
// ただしOnStereoModeChangeは複数回呼ばれるので問題なさそう

bool CDataBroadcastingWV2::OnAudioStreamChange(int Stream)
{
    UNREFERENCED_PARAMETER(Stream);
    this->UpdateAudioStream();
    return true;
}


bool CDataBroadcastingWV2::OnStereoModeChange(int StereoMode)
{
    UNREFERENCED_PARAMETER(StereoMode);
    this->UpdateAudioStream();
    return true;
}

void CDataBroadcastingWV2::OnAudioFormatChange()
{
    this->UpdateAudioStream();
}

void CDataBroadcastingWV2::RestoreMainAudio()
{
    if (this->isPlayingMainAudio)
    {
        return;
    }
    this->isPlayingMainAudio = true;
    this->SelectAudio(this->mainAudio);
}

void CDataBroadcastingWV2::SelectAudio(Audio audio)
{
    if (audio.componentId.has_value())
    {
        TVTest::AudioSelectInfo asi = { sizeof(asi) };
        asi.ComponentTag = audio.componentId.value();
        asi.Flags = TVTest::AUDIO_SELECT_FLAG_COMPONENT_TAG;
        if (audio.dualMonoChannel.has_value())
        {
            asi.Flags |= TVTest::AUDIO_SELECT_FLAG_DUAL_MONO;
            asi.DualMono = audio.dualMonoChannel.value();
        }
        this->m_pApp->SelectAudio(&asi);
    }
    else if (audio.index.has_value())
    {
        this->m_pApp->SetAudioStream(audio.index.value());
    }
}

Audio CDataBroadcastingWV2::GetSelectedAudio()
{
    TVTest::AudioSelectInfo asi = { sizeof(asi) };
    if (this->m_pApp->GetSelectedAudio(&asi))
    {
        if (asi.Index == -1)
        {
            return Audio();
        }
        return Audio(asi.ComponentTag, asi.DualMono);
    }
    auto index = this->m_pApp->GetAudioStream();
    return Audio(index);
}

void CDataBroadcastingWV2::CreateOneSegWindow()
{
    if (this->hOneSegWnd != nullptr)
    {
        return;
    }
    this->oneSegWindowIsShown = true;
    this->oneSegWindow = std::make_unique<OneSegWindow>(
        this->m_pApp->GetAppWindow(),
        g_hinstDLL,
        this->hContainerWnd,
        this->webViewController,
        [this]()
        {
            this->oneSegWindowIsShown = false;
            this->webViewController->put_ParentWindow(this->hContainerWnd);
            PostMessageW(this->hMessageWnd, WM_APP_RESIZE, 0, 0);
            this->hOneSegWnd = nullptr;
            if (this->currentServiceIsOneSeg)
            {
                this->webView->Reload();
            }
            this->UpdateDigitButton();
        }
    );
    this->hOneSegWnd = this->oneSegWindow->GetWindowHandle();
    this->OnDarkModeChanged(this->m_pApp->GetDarkModeStatus() & TVTest::DARK_MODE_STATUS_DIALOG_DARK);
    this->UpdateDigitButton();
}

void CDataBroadcastingWV2::DestroyOneSegWindow()
{
    this->oneSegWindow = nullptr;
}

void CDataBroadcastingWV2::OnDarkModeChanged(bool fDarkMode)
{
    if (this->hOneSegWnd != nullptr)
    {
        this->m_pApp->SetWindowDarkMode(this->hOneSegWnd, this->m_pApp->GetDarkModeStatus() & TVTest::DARK_MODE_STATUS_DIALOG_DARK);
    }
}

void CDataBroadcastingWV2::UpdateDigitButton()
{
    if (this->oneSegWindowIsShown)
    {
        SetDlgItemTextW(this->hRemoteWnd, IDC_KEY_10, L"＊/10");
        SetDlgItemTextW(this->hRemoteWnd, IDC_KEY_12, L"＃/12");
        SetDlgItemTextW(this->hPanelWnd, IDC_KEY_10, L"＊/10");
        SetDlgItemTextW(this->hPanelWnd, IDC_KEY_12, L"＃/12");
    }
    else
    {
        SetDlgItemTextW(this->hRemoteWnd, IDC_KEY_10, L"10");
        SetDlgItemTextW(this->hRemoteWnd, IDC_KEY_12, L"12");
        SetDlgItemTextW(this->hPanelWnd, IDC_KEY_10, L"10");
        SetDlgItemTextW(this->hPanelWnd, IDC_KEY_12, L"12");
    }
}

// ---------------------------------------------------------------
// 監査指摘対応ヘルパー (Html5Engine.inlより前に置き、inl側からも呼べるようにする)
// ---------------------------------------------------------------

static std::string JsonStringField(const nlohmann::json& json, const char* key)
{
    if (json.is_object() && json.contains(key) && json[key].is_string())
    {
        return json[key].get<std::string>();
    }
    return {};
}

static long long JsonIntField(const nlohmann::json& json, const char* key, long long fallback = 0)
{
    if (json.is_object() && json.contains(key) && json[key].is_number_integer())
    {
        return json[key].get<long long>();
    }
    return fallback;
}

uint64_t CDataBroadcastingWV2::BumpHtml5Generation()
{
    return ++this->html5Generation;
}

bool CDataBroadcastingWV2::IsCurrentHtml5Generation(uint64_t generation) const
{
    return generation == this->html5Generation && !this->html5StopRequested;
}

std::string CDataBroadcastingWV2::Html5LaunchKey(const nlohmann::json& launch)
{
    auto profile = JsonStringField(launch, "profile");
    if (profile.empty())
    {
        profile = "hybridcast";
    }
    return profile + "|" + std::to_string(JsonIntField(launch, "organizationId"))
        + "|" + std::to_string(JsonIntField(launch, "applicationId"))
        + "|" + JsonStringField(launch, "url");
}

void CDataBroadcastingWV2::MarkHtml5ManuallyStopped()
{
    if (this->html5Launch.is_object() && !JsonStringField(this->html5Launch, "url").empty())
    {
        this->html5ManualStopKey = Html5LaunchKey(this->html5Launch);
    }
    this->html5StopRequested = true;
    this->BumpHtml5Generation();
}

bool CDataBroadcastingWV2::IsHtml5AutoStartSuppressed(const nlohmann::json& launch) const
{
    // URLが変わった場合は別アプリとして扱い、抑止しない (URL変更での切替)。
    return !this->html5ManualStopKey.empty()
        && this->html5ManualStopKey == Html5LaunchKey(launch);
}

void CDataBroadcastingWV2::ClearHtml5AutoStartSuppression()
{
    this->html5ManualStopKey.clear();
    this->html5StopRequested = false;
}

bool CDataBroadcastingWV2::IsHtml5KeyRefused(const std::string& name)
{
    std::wstringstream ss(this->GetIniItem(L"Html5RefusedKeys", L""));
    std::wstring item;
    while (std::getline(ss, item, L','))
    {
        auto first = item.find_first_not_of(L" \t\r\n");
        if (first == std::wstring::npos)
        {
            continue;
        }
        auto last = item.find_last_not_of(L" \t\r\n");
        if (wstrToUTF8String(item.substr(first, last - first + 1).c_str()) == name)
        {
            return true;
        }
    }
    return false;
}

int CDataBroadcastingWV2::GetHtml5EventMask()
{
    // iniの負数・範囲外をそのままJSONへ流さない。
    return this->GetIniItem(L"Html5EventMask", 0xffff) & 0xffff;
}

int CDataBroadcastingWV2::GetCASystemId() const
{
    return this->caSystemId.load();
}

bool CDataBroadcastingWV2::ValidateHtml5KeyCodeOverride(const std::string& name, int value) const
{
    // Html5KeyCodes / Html5KeySetValues の上書き検証用。
    // 未知の名前・範囲外の値は受け付けない (inl側のParseNameValueListで使う前提)。
    if (value <= 0 || value > 0xffff || name.size() < 3 || name.size() > 32)
    {
        return false;
    }
    static const char* known[] = {
        "VK_LEFT", "VK_UP", "VK_RIGHT", "VK_DOWN", "VK_ENTER", "VK_BACK",
        "VK_RED", "VK_GREEN", "VK_YELLOW", "VK_BLUE",
        "VK_0", "VK_1", "VK_2", "VK_3", "VK_4", "VK_5", "VK_6", "VK_7", "VK_8", "VK_9",
        "VK_10", "VK_11", "VK_12", "VK_DBUTTON",
        "VK_PLAY", "VK_PAUSE", "VK_PLAY_PAUSE", "VK_STOP",
        "VK_FAST_FWD", "VK_REWIND", "VK_TRACK_NEXT", "VK_TRACK_PREV",
        "VK_VCR_OTHER", "VK_PAGE_UP", "VK_PAGE_DOWN", "VK_TAB",
        "RED", "GREEN", "YELLOW", "BLUE", "NAVIGATION", "VCR", "NUMERIC", "DBUTTON",
    };
    for (auto candidate : known)
    {
        if (name == candidate)
        {
            return true;
        }
    }
    return false;
}

bool CDataBroadcastingWV2::WriteTextFileAtomically(const std::filesystem::path& path, const std::string& content, std::wstring* error)
{
    auto tempPath = path;
    tempPath += L".tmp." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64());
    {
        std::ofstream ofs(tempPath, std::ios::binary | std::ios::trunc);
        if (!ofs)
        {
            if (error) *error = L"一時ファイルを開けません: " + tempPath.wstring();
            return false;
        }
        ofs.write(content.data(), (std::streamsize)content.size());
        ofs.flush();
        if (!ofs)
        {
            if (error) *error = L"一時ファイルへの書き込みに失敗しました: " + tempPath.wstring();
            ofs.close();
            std::error_code ec;
            std::filesystem::remove(tempPath, ec);
            return false;
        }
    }
    if (!MoveFileExW(tempPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        if (error) *error = L"ファイルの置換に失敗しました: " + path.wstring();
        std::error_code ec;
        std::filesystem::remove(tempPath, ec);
        return false;
    }
    return true;
}

bool CDataBroadcastingWV2::BackupCorruptFile(const std::filesystem::path& path, std::wstring* backupPath)
{
    SYSTEMTIME st = {};
    GetLocalTime(&st);
    wchar_t stamp[32] = {};
    swprintf_s(stamp, L".corrupt.%04d%02d%02d%02d%02d%02d",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    for (int i = 0; i < 100; i++)
    {
        auto candidate = path;
        candidate += stamp;
        if (i > 0)
        {
            candidate += L"." + std::to_wstring(i);
        }
        std::error_code ec;
        if (std::filesystem::exists(candidate, ec))
        {
            continue;
        }
        if (MoveFileExW(path.c_str(), candidate.c_str(), MOVEFILE_WRITE_THROUGH))
        {
            if (backupPath) *backupPath = candidate.wstring();
            return true;
        }
        return false;
    }
    return false;
}

bool CDataBroadcastingWV2::ReadJsonFileWithCorruptBackup(const std::filesystem::path& path, nlohmann::json& out, bool& existed)
{
    existed = false;
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs)
    {
        return false;
    }
    existed = true;
    std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    out = nlohmann::json::parse(content, nullptr, false);
    if (out.is_discarded())
    {
        // 破損時に黙って消失させない: 退避して警告を残す。
        ifs.close();
        std::wstring backup;
        if (this->BackupCorruptFile(path, &backup))
        {
            this->m_pApp->AddLog((L"保存ファイルが破損していたため退避しました: " + backup).c_str(), TVTest::LOG_TYPE_WARNING);
        }
        else
        {
            this->m_pApp->AddLog((L"保存ファイルが破損していますが退避できませんでした: " + path.wstring()).c_str(), TVTest::LOG_TYPE_WARNING);
        }
        return false;
    }
    return true;
}

CDataBroadcastingWV2::Html5StorageArea CDataBroadcastingWV2::ClassifyHtml5StorageKey(
    const std::string& key, const std::string& explicitArea) const
{
    // 証明書領域は明示指定でのみ決まる。キー名に"cert"を含むだけでは入れない。
    if (explicitArea == "cert") return Html5StorageArea::Cert;
    if (explicitArea == "local") return Html5StorageArea::Local;
    if (explicitArea == "volatile") return Html5StorageArea::Volatile;
    if (explicitArea == "common") return Html5StorageArea::Common;
    auto isGreg = [](const std::string& k) {
        for (const char* prefix : { "greg", "ureg" })
        {
            auto len = strlen(prefix);
            if (k.size() > len && k.compare(0, len, prefix) == 0
                && std::all_of(k.begin() + (std::ptrdiff_t)len, k.end(),
                    [](unsigned char c) { return std::isdigit(c); }))
            {
                return true;
            }
        }
        return false;
    };
    if (isGreg(key))
    {
        return Html5StorageArea::Volatile;
    }
    // 事業者専用領域はキー構造 (接頭辞) で決まる既存仕様を維持する。
    if (key.starts_with("_wlocal") || key.starts_with("_local")
        || key.find(":_wlocal") != std::string::npos || key.find(":_local") != std::string::npos)
    {
        return Html5StorageArea::Local;
    }
    return Html5StorageArea::Common;
}

void CDataBroadcastingWV2::SetHtml5StorageEntry(const std::string& key, const std::string& value, Html5StorageArea area)
{
    if (area == Html5StorageArea::Volatile)
    {
        // Gregの正本はここだけ。不揮発ストレージ側には残さない。
        this->html5Greg[key] = value;
        this->html5Storage.erase(key);
        this->html5StorageAreas.erase(key);
        return;
    }
    this->html5Storage[key] = value;
    this->html5StorageAreas[key] = area;
}

bool CDataBroadcastingWV2::RemoveHtml5StorageEntry(const std::string& key)
{
    bool removed = this->html5Greg.erase(key) > 0;
    removed = (this->html5Storage.erase(key) > 0) || removed;
    this->html5StorageAreas.erase(key);
    return removed;
}

std::optional<std::string> CDataBroadcastingWV2::GetHtml5StorageEntry(const std::string& key) const
{
    auto greg = this->html5Greg.find(key);
    if (greg != this->html5Greg.end())
    {
        return greg->second;
    }
    auto it = this->html5Storage.find(key);
    if (it != this->html5Storage.end())
    {
        return it->second;
    }
    return std::nullopt;
}

std::filesystem::path CDataBroadcastingWV2::EnsureDrcsCacheDirectory()
{
    auto directory = std::filesystem::path(this->baseDirectory) / L"drcs-cache";
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    if (ec)
    {
        this->m_pApp->AddLog((L"DRCSキャッシュ用ディレクトリを作成できませんでした: " + directory.wstring()).c_str(),
            TVTest::LOG_TYPE_WARNING);
    }
    return directory;
}

bool CDataBroadcastingWV2::DeleteAllSavedData(std::wstring& report)
{
    report.clear();
    auto addLine = [&report](const std::wstring& line) {
        if (!report.empty()) report += L"\n";
        report += line;
    };
    bool ok = true;
    // HTML5ストレージ (共通・事業者専用・証明書) とGreg
    this->html5Storage.clear();
    this->html5StorageAreas.clear();
    this->html5Greg.clear();
    this->html5StorageLoaded = true;
    for (const wchar_t* name : { L"aribhtml5_storage.json", L"aribhtml5_storage_local.json", L"aribhtml5_storage_cert.json" })
    {
        std::error_code ec;
        auto path = std::filesystem::path(this->baseDirectory) / name;
        if (std::filesystem::exists(path, ec) && !std::filesystem::remove(path, ec))
        {
            ok = false;
            addLine(L"削除できませんでした: " + path.wstring());
        }
    }
    addLine(L"HTML5ストレージ (共通・事業者専用・証明書領域) とGregを削除しました。");
    // 予約
    {
        std::lock_guard<std::mutex> lock(this->reservationsMutex);
        this->reservations = nlohmann::json::array();
        this->reservationsLoaded = true;
    }
    {
        std::error_code ec;
        auto path = std::filesystem::path(this->baseDirectory) / L"reservations.json";
        if (std::filesystem::exists(path, ec) && !std::filesystem::remove(path, ec))
        {
            ok = false;
            addLine(L"削除できませんでした: " + path.wstring());
        }
    }
    addLine(L"視聴・録画予約を削除しました。");
    // 視聴履歴
    {
        std::lock_guard<std::mutex> lock(this->receiverSnapshotMutex);
        this->viewingHistory = nlohmann::json::array();
        this->viewingHistoryLoaded = true;
    }
    {
        std::error_code ec;
        auto path = std::filesystem::path(this->baseDirectory) / L"viewing-history.json";
        if (std::filesystem::exists(path, ec) && !std::filesystem::remove(path, ec))
        {
            ok = false;
            addLine(L"削除できませんでした: " + path.wstring());
        }
    }
    addLine(L"視聴履歴を削除しました。");
    // CSボード等のお知らせ
    {
        std::lock_guard<std::mutex> lock(this->noticesMutex);
        this->notices = nlohmann::json::array();
        this->noticesLoaded = true;
        this->pendingNoticeOverlay = nlohmann::json();
    }
    {
        std::error_code ec;
        auto path = std::filesystem::path(this->baseDirectory) / L"notices.json";
        if (std::filesystem::exists(path, ec) && !std::filesystem::remove(path, ec))
        {
            ok = false;
            addLine(L"削除できませんでした: " + path.wstring());
        }
    }
    addLine(L"CSボード等のお知らせを削除しました。");
    // DRCSキャッシュ (保存先のみ確保している段階でも削除対象に含める)
    {
        std::error_code ec;
        auto directory = std::filesystem::path(this->baseDirectory) / L"drcs-cache";
        if (std::filesystem::exists(directory, ec))
        {
            std::filesystem::remove_all(directory, ec);
            if (ec)
            {
                ok = false;
                addLine(L"削除できませんでした: " + directory.wstring());
            }
        }
    }
    addLine(L"DRCSキャッシュを削除しました。");
    // DIAL用UDN (次回起動時に再生成される)
    this->companionUdn.clear();
    {
        std::error_code ec;
        auto path = std::filesystem::path(this->baseDirectory) / L"companion_udn.txt";
        if (std::filesystem::exists(path, ec) && !std::filesystem::remove(path, ec))
        {
            ok = false;
            addLine(L"削除できませんでした: " + path.wstring());
        }
    }
    addLine(L"外部端末連携の識別子 (UDN) を削除しました。次回有効化時に再生成されます。");
    // WebView2プロファイル: 使用中は削除できないため明示して予約する。
    if (this->webViewEnvironment || this->webViewController || this->html5Controller)
    {
        this->pendingWebView2ProfileDelete = true;
        addLine(L"WebView2プロファイルは使用中のため、プラグインを無効化した時点で削除します。");
    }
    else
    {
        std::error_code ec;
        std::filesystem::remove_all(this->webView2DataDirectory, ec);
        if (ec)
        {
            ok = false;
            addLine(L"WebView2プロファイルを削除できませんでした: " + this->webView2DataDirectory);
        }
        else
        {
            addLine(L"WebView2プロファイルを削除しました。");
        }
    }
    addLine(L"BML保存領域は削除メッセージで別途削除します。");
    this->m_pApp->AddLog(L"保存領域のすべて削除を実行しました。", TVTest::LOG_TYPE_INFORMATION);
    return ok;
}

bool CDataBroadcastingWV2::TryQueueCompanionMessage(const nlohmann::json& message)
{
    {
        std::lock_guard<std::mutex> lock(this->companionQueueMutex);
        if (this->companionQueue.size() >= 64)
        {
            // 溢れたら正直に失敗を返す (ok:trueを返さないための材料)。
            return false;
        }
        this->companionQueue.push_back(message);
    }
    if (this->hMessageWnd)
    {
        PostMessageW(this->hMessageWnd, WM_APP_COMPANION, 0, 0);
    }
    return true;
}

std::string CDataBroadcastingWV2::GetOrCreateCompanionUdn()
{
    if (!this->companionUdn.empty())
    {
        return this->companionUdn;
    }
    auto path = std::filesystem::path(this->baseDirectory) / L"companion_udn.txt";
    {
        std::ifstream ifs(path, std::ios::binary);
        if (ifs)
        {
            std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            auto first = content.find_first_not_of(" \t\r\n");
            auto last = content.find_last_not_of(" \t\r\n");
            if (first != std::string::npos)
            {
                content = content.substr(first, last - first + 1);
            }
            // "uuid:" + 36文字のGUID形式だけを受け付ける。
            bool valid = content.size() == 41 && content.compare(0, 5, "uuid:") == 0
                && std::all_of(content.begin() + 5, content.end(), [](unsigned char c) {
                    return std::isxdigit(c) || c == '-';
                });
            if (valid)
            {
                this->companionUdn = content;
                return this->companionUdn;
            }
        }
    }
    GUID guid = {};
    if (FAILED(CoCreateGuid(&guid)))
    {
        // 生成できない場合は起動ごとに変わる値で代替し、固定文字列にはしない。
        guid.Data1 = (DWORD)GetTickCount64() ^ GetCurrentProcessId();
        guid.Data2 = (WORD)(GetTickCount64() >> 16);
        guid.Data3 = (WORD)GetCurrentProcessId();
        for (int i = 0; i < 8; i++)
        {
            guid.Data4[i] = (BYTE)(GetTickCount64() >> (i * 4));
        }
    }
    wchar_t guidText[64] = {};
    if (StringFromGUID2(guid, guidText, _countof(guidText)) <= 0)
    {
        this->companionUdn = "uuid:00000000-0000-4000-8000-" + std::to_string(GetCurrentProcessId());
        return this->companionUdn;
    }
    std::wstring text(guidText);
    if (text.size() >= 2 && text.front() == L'{' && text.back() == L'}')
    {
        text = text.substr(1, text.size() - 2);
    }
    auto utf8 = wstrToUTF8String(text.c_str());
    std::transform(utf8.begin(), utf8.end(), utf8.begin(),
        [](unsigned char c) { return (char)std::tolower(c); });
    this->companionUdn = "uuid:" + utf8;
    std::wstring error;
    if (!this->WriteTextFileAtomically(path, this->companionUdn + "\n", &error))
    {
        this->m_pApp->AddLog((L"UDNを永続化できませんでした (起動ごとに変わります): " + error).c_str(), TVTest::LOG_TYPE_WARNING);
    }
    return this->companionUdn;
}

bool CDataBroadcastingWV2::IsCompanionLoopbackAddress(const std::string& address)
{
    if (address == "::1" || address == "localhost")
    {
        return true;
    }
    in_addr addr = {};
    if (InetPtonA(AF_INET, address.c_str(), &addr) == 1)
    {
        return (ntohl(addr.s_addr) >> 24) == 127;
    }
    return false;
}

std::string CDataBroadcastingWV2::ResolveCompanionAdvertiseAddress(
    const std::string& bindAddress, const std::string& configured) const
{
    // 明示設定が実アドレスならそれを使う。
    if (!configured.empty() && configured != "127.0.0.1" && configured != "0.0.0.0" && configured != "::1")
    {
        return configured;
    }
    // 特定アドレスで待ち受けているならそれが実アドレス。
    if (!bindAddress.empty() && bindAddress != "0.0.0.0" && !IsCompanionLoopbackAddress(bindAddress))
    {
        return bindAddress;
    }
    // 既定 (127.0.0.1) のまま広告しないよう、実インターフェースのIPv4を探す。
    WSADATA wsa = {};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0)
    {
        char hostName[256] = {};
        std::string result;
        if (gethostname(hostName, sizeof(hostName)) == 0)
        {
            addrinfo hints = {};
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_STREAM;
            addrinfo* infos = nullptr;
            if (getaddrinfo(hostName, nullptr, &hints, &infos) == 0)
            {
                for (auto info = infos; info; info = info->ai_next)
                {
                    char text[64] = {};
                    auto* sin = (sockaddr_in*)info->ai_addr;
                    if (InetNtopA(AF_INET, &sin->sin_addr, text, sizeof(text)))
                    {
                        std::string candidate(text);
                        if (!IsCompanionLoopbackAddress(candidate)
                            && candidate.compare(0, 8, "169.254.") != 0)
                        {
                            result = candidate;
                            break;
                        }
                    }
                }
                freeaddrinfo(infos);
            }
        }
        WSACleanup();
        if (!result.empty())
        {
            return result;
        }
    }
    return configured.empty() ? std::string("127.0.0.1") : configured;
}

bool CDataBroadcastingWV2::ValidateCompanionMessage(const nlohmann::json& message, std::string& error) const
{
    error.clear();
    if (!message.is_object())
    {
        error = "message must be an object";
        return false;
    }
    auto type = JsonStringField(message, "type");
    if (type.empty() || type.size() > 32)
    {
        error = "type must be a non-empty string";
        return false;
    }
    auto checkInt = [&message, &error](const char* key, bool required, long long minValue, long long maxValue) {
        if (!message.contains(key))
        {
            if (required) error = std::string(key) + " is required";
            return !required;
        }
        if (!message[key].is_number_integer())
        {
            error = std::string(key) + " must be an integer";
            return false;
        }
        auto value = message[key].get<long long>();
        if (value < minValue || value > maxValue)
        {
            error = std::string(key) + " is out of range";
            return false;
        }
        return true;
    };
    if (type == "launch")
    {
        auto url = JsonStringField(message, "url");
        if (!(url.starts_with("http://") || url.starts_with("https://")) || url.size() > 2048)
        {
            error = "url must be an http(s) string";
            return false;
        }
        return checkInt("organizationId", false, 0, 0xffffffffLL)
            && checkInt("applicationId", false, 0, 0xffff);
    }
    if (type == "tune")
    {
        return checkInt("originalNetworkId", true, 0, 0xffff)
            && checkInt("transportStreamId", true, 0, 0xffff)
            && checkInt("serviceId", true, 0, 0xffff);
    }
    if (type == "key")
    {
        auto name = JsonStringField(message, "name");
        bool valid = !name.empty() && name.size() <= 32
            && std::all_of(name.begin(), name.end(), [](unsigned char c) {
                return std::isalnum(c) || c == '_';
            });
        if (!valid)
        {
            error = "name must be an alphanumeric key name";
            return false;
        }
        return true;
    }
    // 未知のtypeはHTML5側へ渡す既存仕様を維持するが、dataの型だけは確認する。
    if (message.contains("data") && !message["data"].is_object() && !message["data"].is_array()
        && !message["data"].is_string() && !message["data"].is_number() && !message["data"].is_boolean())
    {
        error = "data has an unsupported type";
        return false;
    }
    return true;
}

int CDataBroadcastingWV2::GetDB4KPendingTimeoutMs()
{
    // 新規ini (後方互換の追加)。未受信ファイルの待ち時間を短縮できる。
    // 既定は従来15秒から5秒へ短縮する想定 (inl側で使う前提、要README記載)。
    auto value = this->GetIniItem(L"Db4kPendingTimeoutMs", 5000);
    if (value < 0) value = 0;
    if (value > 15000) value = 15000;
    return value;
}

bool CDataBroadcastingWV2::CheckDB4KModuleAbi(HMODULE module, std::string& report)
{
    report.clear();
    this->db4kAbiChecked = true;
    if (!module)
    {
        report = "module not loaded";
        this->db4kAbiReport = report;
        return false;
    }
    // 相手にバージョン欄が無いため、エクスポート集合のシグネチャで確認する。
    // バージョン取得用らしいエクスポートがあっても、署名が不明な関数は呼ばない。
    struct ExportCheck { const char* name; bool required; };
    static const ExportCheck exports[] = {
        { "DB4K_GetApplicationInfo", true },
        { "DB4K_GetFileByPath", true },
        { "DB4K_SetCallback", false },
        { "DB4K_GetFileContentType", false },
        { "DB4K_ListFiles", false },
    };
    bool ok = true;
    for (auto&& entry : exports)
    {
        bool present = GetProcAddress(module, entry.name) != nullptr;
        if (!report.empty()) report += ",";
        report += entry.name;
        report += present ? "=present" : "=missing";
        if (entry.required && !present)
        {
            ok = false;
        }
    }
    for (const char* name : { "DB4K_GetAbiVersion", "DB4K_GetVersion", "DB4K_GetApiVersion" })
    {
        if (GetProcAddress(module, name))
        {
            report += ",";
            report += name;
            report += "=present(not called: signature unknown)";
        }
    }
    wchar_t modulePath[MAX_PATH] = {};
    if (GetModuleFileNameW(module, modulePath, _countof(modulePath)))
    {
        report += ",module=" + wstrToUTF8String(modulePath);
    }
    this->db4kAbiReport = report;
    if (!ok)
    {
        this->SetDB4KStatus("abi-mismatch: " + report);
    }
    return ok;
}

std::optional<std::string> CDataBroadcastingWV2::ChooseUniqueDB4KFile(
    const std::string& fileList, const std::string& requestedPath) const
{
    // パスを1階層ずつ削って同名ファイルを拾う方式の厳格化:
    // 完全一致か、セグメント境界での一意な接尾一致だけを受け付ける。
    // ベース名だけの一致は同名取り違えになるため受け付けない。
    auto normalize = [](std::string path) {
        auto q = path.find_first_of("?#");
        if (q != std::string::npos) path.resize(q);
        std::replace(path.begin(), path.end(), '\\', '/');
        while (!path.empty() && path.front() == '/') path.erase(0, 1);
        return path;
    };
    auto requested = normalize(requestedPath);
    if (requested.empty() || requested.find("..") != std::string::npos)
    {
        return std::nullopt;
    }
    std::vector<std::string> candidates;
    std::string current;
    auto flush = [&]() {
        auto candidate = normalize(current);
        current.clear();
        if (!candidate.empty())
        {
            candidates.push_back(candidate);
        }
    };
    for (char c : fileList)
    {
        if (c == '\n' || c == '\r' || c == ',' || c == ';')
        {
            flush();
        }
        else
        {
            current.push_back(c);
        }
    }
    flush();
    for (auto&& candidate : candidates)
    {
        if (candidate == requested)
        {
            return candidate;
        }
    }
    std::optional<std::string> match;
    for (auto&& candidate : candidates)
    {
        bool suffix = requested.size() > candidate.size()
            && requested.compare(requested.size() - candidate.size(), candidate.size(), candidate) == 0
            && requested[requested.size() - candidate.size() - 1] == '/';
        if (suffix)
        {
            if (match.has_value() && match.value() != candidate)
            {
                return std::nullopt;
            }
            match = candidate;
        }
    }
    return match;
}

void CDataBroadcastingWV2::SetDB4KStatus(const std::string& status)
{
    this->db4kLastStatus = status;
}

std::string CDataBroadcastingWV2::GetDB4KStatus() const
{
    return this->db4kLastStatus;
}

bool CDataBroadcastingWV2::IsSeriesReservation(const nlohmann::json& reservation)
{
    if (!reservation.is_object())
    {
        return false;
    }
    if (reservation.contains("series") && reservation["series"].is_boolean())
    {
        return reservation["series"].get<bool>();
    }
    if (reservation.contains("seriesId")
        && (reservation["seriesId"].is_string() || reservation["seriesId"].is_number_integer()))
    {
        return true;
    }
    return reservation.contains("repeat") && !reservation["repeat"].is_null();
}

std::optional<long long> CDataBroadcastingWV2::ReservationTimeMillis(
    const nlohmann::json& reservation, const char* key)
{
    // null・欠落・型違いは「未定」として扱い、0 (即時実行) と混同しない。
    if (!reservation.is_object() || !reservation.contains(key)
        || !reservation[key].is_number_integer())
    {
        return std::nullopt;
    }
    auto value = reservation[key].get<long long>();
    if (value <= 0)
    {
        return std::nullopt;
    }
    return value;
}

bool CDataBroadcastingWV2::ValidateReservationForStorage(
    const nlohmann::json& reservation, std::string& error) const
{
    error.clear();
    if (!reservation.is_object())
    {
        error = "reservation must be an object";
        return false;
    }
    auto kind = JsonStringField(reservation, "kind");
    if (kind != "tune" && kind != "record")
    {
        error = "kind must be tune or record";
        return false;
    }
    for (const char* key : { "originalNetworkId", "transportStreamId", "serviceId" })
    {
        if (!reservation.contains(key) || !reservation[key].is_number_integer())
        {
            error = std::string(key) + " must be an integer";
            return false;
        }
        auto value = reservation[key].get<long long>();
        if (value < 0 || value > 0xffff)
        {
            error = std::string(key) + " is out of range";
            return false;
        }
    }
    // 開始時刻nullはシリーズ予約・イベント指定ではあり得るため保存は許す。
    // ただし実行側は未定として扱い、即時実行してはならない。
    for (const char* key : { "startTimeUnixMillis", "expireTimeUnixMillis" })
    {
        if (reservation.contains(key) && !reservation[key].is_null()
            && !reservation[key].is_number_integer())
        {
            error = std::string(key) + " must be an integer or null";
            return false;
        }
    }
    // 長さnullも保存は許すが、実行側は無期限録画にしてはならない
    // (停止条件が決まるまで開始しないか、明示的な上限を付けること)。
    if (reservation.contains("durationSeconds") && !reservation["durationSeconds"].is_null())
    {
        if (!reservation["durationSeconds"].is_number_integer()
            || reservation["durationSeconds"].get<long long>() <= 0)
        {
            error = "durationSeconds must be a positive integer or null";
            return false;
        }
    }
    if (reservation.contains("timed") && !reservation["timed"].is_boolean())
    {
        error = "timed must be a boolean";
        return false;
    }
    if (reservation.value("timed", false))
    {
        // 時刻指定予約は開始時刻と長さが確定していないと実行できない。
        auto start = ReservationTimeMillis(reservation, "startTimeUnixMillis");
        if (!start)
        {
            error = "timed reservation requires startTimeUnixMillis";
            return false;
        }
        if (!reservation.contains("durationSeconds")
            || !reservation["durationSeconds"].is_number_integer()
            || reservation["durationSeconds"].get<long long>() <= 0
            || reservation["durationSeconds"].get<long long>() > 12 * 60 * 60)
        {
            error = "timed reservation requires durationSeconds within 12 hours";
            return false;
        }
    }
    if (reservation.contains("series") && !reservation["series"].is_boolean())
    {
        error = "series must be a boolean";
        return false;
    }
    if (reservation.contains("seriesId") && !reservation["seriesId"].is_null()
        && !reservation["seriesId"].is_string() && !reservation["seriesId"].is_number_integer())
    {
        error = "seriesId must be a string, integer or null";
        return false;
    }
    return true;
}

nlohmann::json CDataBroadcastingWV2::FindReservationConflicts(const nlohmann::json& list) const
{
    nlohmann::json conflicts = nlohmann::json::array();
    if (!list.is_array())
    {
        return conflicts;
    }
    for (size_t i = 0; i < list.size(); i++)
    {
        for (size_t j = i + 1; j < list.size(); j++)
        {
            auto&& a = list[i];
            auto&& b = list[j];
            if (!a.is_object() || !b.is_object())
            {
                continue;
            }
            bool sameService = JsonIntField(a, "originalNetworkId", -1) == JsonIntField(b, "originalNetworkId", -2)
                && JsonIntField(a, "transportStreamId", -1) == JsonIntField(b, "transportStreamId", -2)
                && JsonIntField(a, "serviceId", -1) == JsonIntField(b, "serviceId", -2);
            if (sameService)
            {
                continue;
            }
            auto startA = ReservationTimeMillis(a, "startTimeUnixMillis");
            auto startB = ReservationTimeMillis(b, "startTimeUnixMillis");
            if (!startA || !startB)
            {
                conflicts.push_back({
                    { "a", i }, { "b", j }, { "reason", "unknown-start" },
                });
                continue;
            }
            auto durationA = JsonIntField(a, "durationSeconds", 0);
            auto durationB = JsonIntField(b, "durationSeconds", 0);
            if (durationA <= 0 || durationB <= 0)
            {
                // 長さ未定同士・未定と確定の重なりは「競合なし」と言い切らない。
                if (*startA == *startB)
                {
                    conflicts.push_back({
                        { "a", i }, { "b", j }, { "reason", "unknown-duration" },
                    });
                }
                continue;
            }
            long long endA = *startA + durationA * 1000;
            long long endB = *startB + durationB * 1000;
            if (*startA < endB && *startB < endA)
            {
                conflicts.push_back({
                    { "a", i }, { "b", j }, { "reason", "overlap" },
                });
            }
        }
    }
    return conflicts;
}

#include "Html5Engine.inl"

TVTest::CTVTestPlugin* CreatePluginClass()
{
    return new CDataBroadcastingWV2;
}

// レンダラのフィルタ自身が実装しているIBasicVideoを探す (MPC Video Renderer等)
// グラフ経由のIBasicVideoは接続前に判定されてEVR扱いになっていることがある
bool CDataBroadcastingWV2::ProbeRendererBasicVideo()
{
    if (this->basicVideoProbed || !this->graphBuilder || !this->hVideoWnd)
    {
        return this->basicVideo != nullptr;
    }
    WCHAR className[100] = {};
    GetClassNameW(this->hVideoWnd, className, _countof(className));
    this->Html5DebugLog((std::wstring(L"ProbeRendererBasicVideo: hVideoWnd class=") + className).c_str());
    // EVRはウィンドウを動かす方式で問題ないのでMPCVRのみ
    if (!wcsstr(className, L"MPCVR"))
    {
        this->basicVideoProbed = true;
        return false;
    }
    this->basicVideoProbed = true;
    wil::com_ptr<IEnumFilters> filters;
    if (FAILED(this->graphBuilder->EnumFilters(filters.put())))
    {
        return false;
    }
    wil::com_ptr<IBaseFilter> filter;
    while (filters->Next(1, filter.put(), nullptr) == S_OK)
    {
        auto bv = filter.try_query<IBasicVideo>();
        long l, t, w, h;
        if (bv && SUCCEEDED(bv->GetDestinationPosition(&l, &t, &w, &h)))
        {
            this->basicVideo = bv;
            this->m_pApp->AddLog(L"動画レンダラのIBasicVideoで映像位置を制御します", TVTest::LOG_TYPE_INFORMATION);
            // 以前にウィンドウを動かしていれば戻す
            if (this->videoWndMoved)
            {
                RECT r;
                if (GetClientRect(this->hContainerWnd, &r))
                {
                    SetWindowPos(this->hVideoWnd, HWND_BOTTOM, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOACTIVATE);
                }
                this->videoWndMoved = false;
            }
            return true;
        }
        filter.reset();
    }
    return false;
}
