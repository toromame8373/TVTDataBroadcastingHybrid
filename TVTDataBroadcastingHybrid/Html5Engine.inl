// ARIB-HTML5 (Hybridcast / BS4K) アプリケーションエンジン
// TVTDataBroadcastingHybrid.cppからincludeされる
//
// BML (WebView#1) からstartAITControlledApp等でlaunchHtml5が送られると
// 2つ目のWebView2 (WebView#2) を映像の上に重ねてHTML5アプリケーションを提示する。
// 放送関連API (navigator.receiverDevice等) はresources/dist/aribhtml5_runtime.jsが文書生成時に注入され提供する。

#include <fstream>
#include <map>
#include <algorithm>
#include <cctype>
#include <cwctype>
#include <chrono>
#include <cstring>
#include <functional>
#include <stdexcept>

static const wchar_t* HTML5_RPC_URL = L"https://tvtdatabroadcastinghybrid-api.invalid/html5rpc";

// ---------------------------------------------------------------
// 設定値の正規化ヘルパー
// ini値・起動パラメータの表記ゆれ (前後空白・大文字小文字等) を
// TS側の正規化 (trim + 小文字化) と同じ規則で吸収する
// ---------------------------------------------------------------

static std::wstring TrimWideSetting(std::wstring value)
{
    return BroadcastSettings::TrimBroadcastSetting(std::move(value));
}

// profile ("hybridcast" / "bs4k") の正規化
static std::string NormalizeProfile(const std::string& profile)
{
    auto first = profile.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
    {
        return "hybridcast";
    }
    auto last = profile.find_last_not_of(" \t\r\n");
    auto result = profile.substr(first, last - first + 1);
    std::transform(result.begin(), result.end(), result.begin(),
        [](unsigned char c) { return (char)std::tolower(c); });
    return result.empty() ? std::string("hybridcast") : result;
}

static std::wstring UpperAsciiWide(std::wstring value)
{
    for (auto&& c : value)
    {
        if (c >= L'a' && c <= L'z')
        {
            c = (wchar_t)(c - L'a' + L'A');
        }
    }
    return value;
}

static std::wstring SanitizeUserAgentPart(std::wstring value)
{
    value = TrimWideSetting(std::move(value));
    for (auto&& c : value)
    {
        if (c == L'(' || c == L')' || c == L';' || c == L'\r' || c == L'\n')
        {
            c = L'_';
        }
    }
    if (value.size() > 64)
    {
        value.resize(64);
    }
    return value;
}

// makeridは6桁16進表記に整える (例: "00" -> "000000", "0x1a" -> "00001a")
// 16進でない値が明示された場合はそのまま (UA用に無害化して) 使う
static std::wstring NormalizeMakerId(std::wstring value)
{
    value = TrimWideSetting(std::move(value));
    if (value.size() > 2 && value[0] == L'0' && (value[1] == L'x' || value[1] == L'X'))
    {
        value = value.substr(2);
    }
    bool hex = !value.empty() && std::all_of(value.begin(), value.end(), [](wchar_t c) {
        return (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F');
    });
    if (!hex)
    {
        auto sanitized = SanitizeUserAgentPart(value);
        return sanitized.empty() ? std::wstring(L"000000") : sanitized;
    }
    for (auto&& c : value)
    {
        if (c >= L'A' && c <= L'F')
        {
            c = (wchar_t)(c - L'A' + L'a');
        }
    }
    if (value.size() < 6)
    {
        value = std::wstring(6 - value.size(), L'0') + value;
    }
    return value;
}

// 版数等の部品。空なら既定値を使う
static std::wstring NormalizeVersionPart(const std::wstring& value, const wchar_t* fallback)
{
    auto result = SanitizeUserAgentPart(value);
    return result.empty() ? std::wstring(fallback) : result;
}

// User-Agent全体の上書き値。CR/LFはヘッダ注入になるため空白に寄せる
static std::wstring NormalizeUserAgentOverride(std::wstring value)
{
    for (auto&& c : value)
    {
        if (c == L'\r' || c == L'\n')
        {
            c = L' ';
        }
    }
    value = TrimWideSetting(std::move(value));
    if (value.size() > 1024)
    {
        value.resize(1024);
        value = TrimWideSetting(std::move(value));
    }
    return value;
}

// DeviceIdentifierの値 (ID文字列) の正規化
// 16進表記 (0x付き含む) と先行ゼロを保持する。数値化して桁を落とさない。
// 種別5 (カードID) は6バイト=16進12桁表記に揃える
static std::string NormalizeDeviceIdentifierValue(std::wstring value, int type)
{
    value = TrimWideSetting(std::move(value));
    value.erase(std::remove_if(value.begin(), value.end(),
        [](wchar_t c) { return c == L' ' || c == L'\t'; }), value.end());
    bool hexPrefix = value.size() > 2 && value[0] == L'0' && (value[1] == L'x' || value[1] == L'X');
    if (hexPrefix)
    {
        value = value.substr(2);
    }
    bool allHex = !value.empty() && std::all_of(value.begin(), value.end(), [](wchar_t c) {
        return (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F');
    });
    bool hasHexLetter = std::any_of(value.begin(), value.end(), [](wchar_t c) {
        return (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F');
    });
    if (allHex && (hexPrefix || hasHexLetter || type == 5))
    {
        for (auto&& c : value)
        {
            if (c >= L'A' && c <= L'F')
            {
                c = (wchar_t)(c - L'A' + L'a');
            }
        }
    }
    if (type == 5 && allHex && value.size() < 12)
    {
        value = std::wstring(12 - value.size(), L'0') + value;
    }
    return wstrToUTF8String(value.c_str());
}

// DeviceIdentifier ini: "5:000000000001,0x10:0x00ab" のような
// 種別:ID のカンマ区切り。種別は10進・16進 (0x) どちらでもよい。
// 戻り値のキーは10進表記に正規化する (runtimeの String(type) 引きに合わせる)
static std::map<std::string, std::string> ParseDeviceIdentifierList(const std::wstring& s)
{
    std::map<std::string, std::string> result;
    std::wstringstream ss(s);
    std::wstring item;
    while (std::getline(ss, item, L','))
    {
        item = TrimWideSetting(item);
        auto pos = item.find(L':');
        if (pos == std::wstring::npos)
        {
            pos = item.find(L'=');
        }
        if (pos == std::wstring::npos)
        {
            continue;
        }
        auto keyText = TrimWideSetting(item.substr(0, pos));
        auto valueText = TrimWideSetting(item.substr(pos + 1));
        if (keyText.empty() || valueText.empty())
        {
            continue;
        }
        try
        {
            size_t parsed = 0;
            auto type = std::stoll(keyText, &parsed, 0);
            if (parsed != keyText.size() || type < 0 || type > 0xffff)
            {
                continue;
            }
            auto value = NormalizeDeviceIdentifierValue(valueText, (int)type);
            if (!value.empty())
            {
                result[std::to_string(type)] = value;
            }
        }
        catch (...)
        {
        }
    }
    return result;
}

// iniのDeviceIdentifierに実カードのIDを重ねる。
// 実カード (種別5) が読めている場合はiniより実カードを優先し、
// iniはカードが無い場合のフォールバックとして使う
static nlohmann::json BuildDeviceIdentifiersJson(const std::wstring& iniValue, const std::string& cardId)
{
    nlohmann::json result = nlohmann::json::object();
    for (auto&& [k, v] : ParseDeviceIdentifierList(iniValue))
    {
        result[k] = v;
    }
    auto normalizedCardId = NormalizeDeviceIdentifierValue(utf8StrToWString(cardId.c_str()), 5);
    if (!normalizedCardId.empty())
    {
        result["5"] = normalizedCardId;
    }
    return result;
}

// ブラウザ既定のUser-Agent (放送サービス情報を付ける前の素の値)。
// 一度カスタムUAを設定するとget_UserAgentでは素の値が取れなくなるため保持する
static std::wstring& Html5BaseUserAgentStorage()
{
    static std::wstring value;
    return value;
}

static bool ContainsOurUserAgentMarker(const std::wstring& userAgent)
{
    return userAgent.find(L"EPG/1.0") != std::wstring::npos
        || userAgent.find(L"Hybridcast/") != std::wstring::npos
        || userAgent.find(L"A-PAB/") != std::wstring::npos
        || userAgent.find(L"DataBroadcastBrowser/") != std::wstring::npos
        || userAgent.find(L"TVTDataBroadcastingHybrid/") != std::wstring::npos;
}

// 素のUser-Agentを取得して保持する。BML側WebViewのUAは書き換えていないため
// そちらから取るのが確実。取れない場合は保持済みの値を返す
static std::wstring CaptureBaseUserAgent(ICoreWebView2* webView)
{
    if (webView)
    {
        wil::com_ptr<ICoreWebView2Settings> settings;
        if (SUCCEEDED(webView->get_Settings(settings.put())) && settings)
        {
            if (auto settings2 = settings.try_query<ICoreWebView2Settings2>())
            {
                wil::unique_cotaskmem_string ua;
                if (SUCCEEDED(settings2->get_UserAgent(ua.put())) && ua.get() && ua.get()[0])
                {
                    std::wstring current(ua.get());
                    if (!ContainsOurUserAgentMarker(current))
                    {
                        Html5BaseUserAgentStorage() = current;
                    }
                }
            }
        }
    }
    return Html5BaseUserAgentStorage();
}

static bool ApplyWebViewUserAgent(ICoreWebView2* webView, const std::wstring& userAgent)
{
    if (!webView || userAgent.empty())
    {
        return false;
    }
    wil::com_ptr<ICoreWebView2Settings> settings;
    if (FAILED(webView->get_Settings(settings.put())) || !settings)
    {
        return false;
    }
    auto settings2 = settings.try_query<ICoreWebView2Settings2>();
    if (!settings2)
    {
        return false;
    }
    // put_UserAgentは次回ナビゲーションから有効になるため、
    // 起動・切替のたびにNavigate前に呼び直す
    return SUCCEEDED(settings2->put_UserAgent(userAgent.c_str()));
}

using GetIniStringFunc = std::function<std::wstring(const wchar_t*, const wchar_t*)>;
using BuildUserAgentFunc = std::function<std::wstring(const std::string&, const std::wstring&)>;

// 用途 (profile) ごとのUser-Agentを解決する。
// iniで全体上書き (Html5UserAgent / Html5UserAgentBS4K) があればそれを優先する
static std::wstring ResolveHtml5UserAgent(const std::string& profile, const std::wstring& baseUserAgent,
    const GetIniStringFunc& getIni, const BuildUserAgentFunc& buildUserAgent)
{
    auto normalizedProfile = NormalizeProfile(profile);
    if (normalizedProfile == "epg")
    {
        // EPG用途はHtml5UserAgent等の上書き対象外。EpgUserAgentの上書きは
        // BuildUserAgent側で処理する。
        return buildUserAgent(normalizedProfile, baseUserAgent);
    }
    auto overrideUserAgent = NormalizeUserAgentOverride(normalizedProfile == "bs4k"
        ? getIni(L"Html5UserAgentBS4K", L"")
        : getIni(L"Html5UserAgent", L""));
    if (!overrideUserAgent.empty())
    {
        return overrideUserAgent;
    }
    return buildUserAgent(normalizedProfile, baseUserAgent);
}

// iniの設定をproxy側へ反映する。
// 証明書検証の無効化はProxyIgnoreCertificateErrors=1の明示許可時のみ。
// BML双方向通信・XML-AITプル取得のUA/Acceptもここで渡す
static void SyncProxySettingsFromIni(ProxySession* session, const std::wstring& baseUserAgent,
    const GetIniStringFunc& getIni, const BuildUserAgentFunc& buildUserAgent)
{
    if (!session)
    {
        return;
    }
    session->SetIgnoreCertificateErrors(
        BroadcastSettings::ParseBroadcastBool(getIni(L"ProxyIgnoreCertificateErrors", L"0"), false));
    session->SetBroadcastRootCert(
        BroadcastSettings::ParseBroadcastBool(getIni(L"ProxyBroadcastRootCert", L"1"), true));
    auto aitUserAgent = NormalizeUserAgentOverride(getIni(L"AitUserAgent", L""));
    if (aitUserAgent.empty())
    {
        aitUserAgent = NormalizeUserAgentOverride(getIni(L"Html5UserAgent", L""));
    }
    if (aitUserAgent.empty())
    {
        aitUserAgent = buildUserAgent("hybridcast", baseUserAgent);
    }
    auto bmlUserAgent = NormalizeUserAgentOverride(getIni(L"BmlUserAgent", L""));
    if (bmlUserAgent.empty())
    {
        bmlUserAgent = buildUserAgent("bml", baseUserAgent);
    }
    session->SetBroadcastHeaders(
        bmlUserAgent,
        aitUserAgent,
        getIni(L"BmlAccept", L""),
        getIni(L"AitAccept", L""));
}

static std::map<std::string, int> ParseNameValueList(const std::wstring& s)
{
    // "VK_RED:403,VK_GREEN:404"
    std::map<std::string, int> result;
    std::wstringstream ss(s);
    std::wstring item;
    while (std::getline(ss, item, L','))
    {
        auto pos = item.find(L':');
        if (pos == std::wstring::npos)
        {
            pos = item.find(L'=');
        }
        if (pos == std::wstring::npos)
        {
            continue;
        }
        auto name = TrimWideSetting(item.substr(0, pos));
        auto value = TrimWideSetting(item.substr(pos + 1));
        if (name.empty() || value.empty())
        {
            continue;
        }
        try
        {
            size_t parsed = 0;
            auto number = std::stoi(value, &parsed, 0);
            if (parsed == value.size())
            {
                result[wstrToUTF8String(name.c_str())] = number;
            }
        }
        catch (...)
        {
        }
    }
    return result;
}

void CDataBroadcastingWV2::InitHtml5()
{
    this->html5Enabled = BroadcastSettings::ParseBroadcastBool(this->GetIniItem(L"EnableHybridcast", L"1"), true);
}

// iniの受信機設定をWebView向けconfigにまとめる。
// キー名と値の正規化はブラウザ側と合わせる (trim + 小文字化、既定値は
// 従来動作を壊さない側)。EPG用User-Agentは解決済みの値を渡す。
// なおTVTest本体がEPG取得に使うUser-Agentはプラグインからは制御できず、
// ここで公開するのはプラグイン自身がEPG用途のHTTP取得を行う場合と
// ブラウザ側が使うための値である。
nlohmann::json CDataBroadcastingWV2::ReceiverSettingsJson()
{
    return {
        { "fontAssignmentMode", wstrToUTF8String(BroadcastSettings::NormalizeFontAssignmentMode(this->GetIniItem(L"FontAssignmentMode", L"split")).c_str()) },
        { "captionLanguage", wstrToUTF8String(BroadcastSettings::NormalizeCaptionLanguage(this->GetIniItem(L"CaptionLanguage", L"ja")).c_str()) },
        { "captionAudioMode", wstrToUTF8String(BroadcastSettings::NormalizeCaptionAudioMode(this->GetIniItem(L"CaptionAudioMode", L"main")).c_str()) },
        { "audioGuide", BroadcastSettings::ParseBroadcastBool(this->GetIniItem(L"AudioGuide", L"0"), false) },
        { "accessibilityCaptionScale", BroadcastSettings::ParseAccessibilityCaptionScale(this->GetIniItem(L"AccessibilityCaptionScale", L"100")) },
        { "accessibilityHighContrast", BroadcastSettings::ParseBroadcastBool(this->GetIniItem(L"AccessibilityHighContrast", L"0"), false) },
        { "epgUserAgent", wstrToUTF8String(this->BuildUserAgent("epg", Html5BaseUserAgentStorage()).c_str()) },
        { "recordingBackend", this->RecordingBackendIsEdcb() ? "edcb" : "internal" },
    };
}

void CDataBroadcastingWV2::SendHtml5Config()
{
    if (!this->webView)
    {
        return;
    }
    // 各項目は個別に例外分離する。予約読み込みやUA組み立てなど
    // 1項目が失敗しても、config自体の送信は止めない (失敗した
    // 項目は既定値で送り、例外はTVTestログに残す)。
    // getResidentAppVersion("AITControlledApp")の戻り値 (IPTVFJが割り当てる値なので設定で与える)
    // ResidentAppVersion=AITControlledApp:IPTVF,HTML5,1.0,0
    nlohmann::json residentAppVersion = nlohmann::json::object();
    RunGuarded(this->m_pApp, L"SendHtml5Config/ResidentAppVersion", [this, &residentAppVersion]() {
        nlohmann::json parsed = nlohmann::json::object();
        auto rav = this->GetIniItem(L"ResidentAppVersion", L"AITControlledApp:IPTV-F,HTML5_ph0,1,0");
        std::wstringstream ss(rav);
        std::wstring item;
        while (std::getline(ss, item, L';'))
        {
            auto pos = item.find(L':');
            if (pos == std::wstring::npos)
            {
                continue;
            }
            auto name = wstrToUTF8String(TrimWideSetting(item.substr(0, pos)).c_str());
            if (name.empty())
            {
                continue;
            }
            nlohmann::json values = nlohmann::json::array();
            std::wstringstream vs(item.substr(pos + 1));
            std::wstring v;
            while (std::getline(vs, v, L','))
            {
                v = TrimWideSetting(v);
                if (!v.empty())
                {
                    values.push_back(wstrToUTF8String(v.c_str()));
                }
            }
            if (!values.empty())
            {
                parsed[name] = values;
            }
        }
        residentAppVersion = parsed;
    });
    RunGuarded(this->m_pApp, L"SendHtml5Config/LoadReservations", [this]() {
        this->LoadReservations();
    });
    nlohmann::json reservations = nlohmann::json::array();
    RunGuarded(this->m_pApp, L"SendHtml5Config/ReservationsSnapshot", [this, &reservations]() {
        std::lock_guard<std::mutex> lock(this->reservationsMutex);
        if (this->reservations.is_array())
        {
            reservations = this->reservations;
        }
    });
    // proxy側の設定 (証明書検証の明示許可・BML/AIT用UAとAccept) をiniから反映する。
    // BML双方向通信とXML-AITプル取得はこの設定で送られる
    RunGuarded(this->m_pApp, L"SendHtml5Config/SyncProxySettings", [this]() {
        SyncProxySettingsFromIni(this->proxySession.get(), CaptureBaseUserAgent(this->webView.get()),
            [this](const wchar_t* key, const wchar_t* def) { return this->GetIniItem(key, def); },
            [this](const std::string& profile, const std::wstring& base) { return this->BuildUserAgent(profile, base); });
    });
    // getIRDID / getDeviceIdentifier用のID一覧 (ini + 実カード。実カード優先)
    RunGuarded(this->m_pApp, L"SendHtml5Config/StartReadCardIdAsync", [this]() {
        this->StartReadCardIdAsync();
    });
    std::string cardId;
    RunGuarded(this->m_pApp, L"SendHtml5Config/CardIdSnapshot", [this, &cardId]() {
        std::lock_guard<std::mutex> lock(this->cardIdMutex);
        cardId = this->cardId;
    });
    nlohmann::json deviceIdentifiers = nlohmann::json::object();
    RunGuarded(this->m_pApp, L"SendHtml5Config/DeviceIdentifiers", [this, &deviceIdentifiers, &cardId]() {
        deviceIdentifiers = BuildDeviceIdentifiersJson(this->GetIniItem(L"DeviceIdentifier", L""), cardId);
    });
    bool autoStartBroadcastAIT = true;
    RunGuarded(this->m_pApp, L"SendHtml5Config/AutoStartBroadcastAIT", [this, &autoStartBroadcastAIT]() {
        autoStartBroadcastAIT = BroadcastSettings::ParseBroadcastBool(this->GetIniItem(L"AutoStartBroadcastAIT", L"1"), true);
    });
    std::string browserVersion = "1.0";
    RunGuarded(this->m_pApp, L"SendHtml5Config/BrowserVersion", [this, &browserVersion]() {
        browserVersion = wstrToUTF8String(NormalizeVersionPart(this->GetIniItem(L"Html5BrowserVersion", L"1.0"), L"1.0").c_str());
    });
    int eventMask = 0xffff;
    RunGuarded(this->m_pApp, L"SendHtml5Config/EventMask", [this, &eventMask]() {
        eventMask = this->GetHtml5EventMask();
    });
    std::string fontAssignmentMode = "split";
    RunGuarded(this->m_pApp, L"SendHtml5Config/FontAssignmentMode", [this, &fontAssignmentMode]() {
        fontAssignmentMode = wstrToUTF8String(BroadcastSettings::NormalizeFontAssignmentMode(this->GetIniItem(L"FontAssignmentMode", L"split")).c_str());
    });
    this->DiagLog(L"html5", L"SendHtml5Config html5Enabled=" + std::to_wstring(this->html5Enabled ? 1 : 0)
        + L" proxySession=" + std::to_wstring(this->proxySession ? 1 : 0)
        + L" enableNetwork=" + std::to_wstring(this->enableNetwork ? 1 : 0));
    nlohmann::json msg{
        { "type", "html5Config" },
        { "enabled", this->html5Enabled && this->proxySession != nullptr },
        { "autoStartBroadcastAIT", autoStartBroadcastAIT },
        { "residentAppVersion", residentAppVersion },
        { "browserVersion", browserVersion },
        { "eventMask", eventMask },
        { "fontAssignmentMode", fontAssignmentMode },
        { "fontBaseUrl", "https://tvtdatabroadcastinghybrid.invalid/dist/" },
        { "reservations", reservations },
        { "deviceIdentifiers", deviceIdentifiers },
    };
    // ReceiverSettingsJsonはBuildUserAgent等を含むため、失敗しても
    // 上の基本項目だけでconfigを送れるよう分離する。
    nlohmann::json receiverSettings = nlohmann::json::object();
    RunGuarded(this->m_pApp, L"SendHtml5Config/ReceiverSettingsJson", [this, &receiverSettings]() {
        auto settings = this->ReceiverSettingsJson();
        if (settings.is_object())
        {
            receiverSettings = settings;
        }
    });
    for (auto&& [key, value] : receiverSettings.items())
    {
        msg[key] = value;
    }
    this->webView->PostWebMessageAsJson(utf8StrToWString(SafeJsonDump(msg).c_str()).c_str());
}

void CDataBroadcastingWV2::TuneToService(int originalNetworkId, int transportStreamId, int serviceId)
{
    TVTest::ChannelSelectInfo info = {};
    info.Size = sizeof(info);
    info.Flags = TVTest::CHANNEL_SELECT_FLAG_STRICTSERVICE | TVTest::CHANNEL_SELECT_FLAG_ALLOWDISABLED;
    // FIXME: original_network_idでない
    info.NetworkID = originalNetworkId;
    info.TransportStreamID = transportStreamId;
    info.ServiceID = serviceId;
    info.Channel = -1;
    info.Space = -1;
    if (!this->m_pApp->SelectChannel(&info))
    {
        int numSpace = 0;
        this->m_pApp->GetTuningSpace(&numSpace);
        bool success = false;
        for (int space = 0; space < numSpace && !success; space++)
        {
            for (int channel = 0; ; channel++)
            {
                TVTest::ChannelInfo channelInfo = {};
                channelInfo.Size = sizeof(channelInfo);
                if (!this->m_pApp->GetChannelInfo(space, channel, &channelInfo))
                {
                    break;
                }
                // FIXME: original_network_idでない
                if (channelInfo.NetworkID == originalNetworkId && channelInfo.TransportStreamID == transportStreamId)
                {
                    success = this->m_pApp->SetChannel(space, channel, serviceId);
                    break;
                }
            }
        }
        if (!success)
        {
            auto msg = (L"データ放送からの選局に失敗しました。映像/音声のないサービスまたはチャンネルスキャンされていない可能性があります。(original_network_id=" + std::to_wstring(originalNetworkId) + L",transport_stream_id=" + std::to_wstring(transportStreamId) + L",service_id=" + std::to_wstring(serviceId) + L")");
            MessageBoxW(this->m_pApp->GetFullscreen() ? this->GetFullscreenWindow() : this->m_pApp->GetAppWindow(), msg.c_str(), nullptr, MB_ICONERROR | MB_OK);
            this->m_pApp->AddLog(msg.c_str(), TVTest::LOG_TYPE_ERROR);
            if (this->html5Active)
            {
                this->StopHtml5(true);
            }
            else if (this->webView)
            {
                this->webView->Reload();
            }
        }
    }
}

std::string CDataBroadcastingWV2::BuildHtml5ConfigScript()
{
    auto&& launch = this->html5Launch;
    auto profile = NormalizeProfile(launch.value("profile", std::string("hybridcast")));
    bool bs4k = profile == "bs4k";

    std::map<std::string, int> keyCodes{
        { "VK_LEFT", 37 }, { "VK_UP", 38 }, { "VK_RIGHT", 39 }, { "VK_DOWN", 40 },
        { "VK_ENTER", 13 }, { "VK_BACK", 461 },
        { "VK_RED", 403 }, { "VK_GREEN", 404 }, { "VK_YELLOW", 405 }, { "VK_BLUE", 406 },
        { "VK_0", 48 }, { "VK_1", 49 }, { "VK_2", 50 }, { "VK_3", 51 }, { "VK_4", 52 },
        { "VK_5", 53 }, { "VK_6", 54 }, { "VK_7", 55 }, { "VK_8", 56 }, { "VK_9", 57 },
        { "VK_10", 522 }, { "VK_11", 523 }, { "VK_12", 524 },
        { "VK_DBUTTON", 528 },
        { "VK_PLAY", 415 }, { "VK_PAUSE", 19 }, { "VK_PLAY_PAUSE", 402 }, { "VK_STOP", 413 },
        { "VK_FAST_FWD", 417 }, { "VK_REWIND", 412 }, { "VK_TRACK_NEXT", 425 }, { "VK_TRACK_PREV", 424 },
        { "VK_VCR_OTHER", 529 }, { "VK_PAGE_UP", 33 }, { "VK_PAGE_DOWN", 34 }, { "VK_TAB", 9 },
    };
    for (auto&& [k, v] : ParseNameValueList(this->GetIniItem(L"Html5KeyCodes", L"")))
    {
        auto name = wstrToUTF8String(UpperAsciiWide(utf8StrToWString(k.c_str())).c_str());
        if (this->ValidateHtml5KeyCodeOverride(name, v))
        {
            keyCodes[name] = v;
        }
    }
    std::map<std::string, int> keySetValues{
        { "RED", 0x1 }, { "GREEN", 0x2 }, { "YELLOW", 0x4 }, { "BLUE", 0x8 },
        { "NAVIGATION", 0x10 }, { "VCR", 0x20 }, { "NUMERIC", 0x100 }, { "DBUTTON", 0x800 },
    };
    for (auto&& [k, v] : ParseNameValueList(this->GetIniItem(L"Html5KeySetValues", L"")))
    {
        auto name = wstrToUTF8String(UpperAsciiWide(utf8StrToWString(k.c_str())).c_str());
        if (keySetValues.count(name) && v >= 0 && v <= 0xffff)
        {
            keySetValues[name] = v;
        }
    }
    nlohmann::json broadcastObjectTypes = nlohmann::json::array();
    {
        // MIMEタイプは前後空白を除去し小文字化、重複は取り除く
        auto types = this->GetIniItem(L"BroadcastObjectTypes", L"video/x-arib2-broadcast,video/x-iptvf-broadcast,video/broadcast,video/x-arib-broadcast");
        std::wstringstream ss(types);
        std::wstring t;
        while (std::getline(ss, t, L','))
        {
            auto normalized = BroadcastSettings::NormalizeBroadcastSetting(t);
            if (normalized.empty())
            {
                continue;
            }
            auto type = wstrToUTF8String(normalized.c_str());
            if (std::find(broadcastObjectTypes.begin(), broadcastObjectTypes.end(), type) == broadcastObjectTypes.end())
            {
                broadcastObjectTypes.push_back(type);
            }
        }
    }
    nlohmann::json refusedKeys = nlohmann::json::array();
    {
        std::wstringstream ss(this->GetIniItem(L"Html5RefusedKeys", L""));
        std::wstring key;
        while (std::getline(ss, key, L','))
        {
            key = UpperAsciiWide(TrimWideSetting(key));
            if (!key.empty())
            {
                refusedKeys.push_back(wstrToUTF8String(key.c_str()));
            }
        }
    }
    // getDeviceIdentifier(5) = カードID (CA_system_id 0x0005)
    // 挿入中の実カードから読み取った値をiniより優先して返す。
    // iniのDeviceIdentifierはカードが無い場合のフォールバックで、
    // 他の種別も含め16進表記・先行ゼロを保持する。
    // 読み取りは別スレッドで行う。ここではブロックせずキャッシュ済みの値を使う
    nlohmann::json deviceIdentifiers;
    {
        this->StartReadCardIdAsync();
        std::string id;
        {
            std::lock_guard<std::mutex> lock(this->cardIdMutex);
            id = this->cardId;
        }
        deviceIdentifiers = BuildDeviceIdentifiersJson(this->GetIniItem(L"DeviceIdentifier", L""), id);
    }
    nlohmann::json config{
        { "profile", profile },
        { "app", {
            { "organizationId", launch.value("organizationId", 0) },
            { "applicationId", launch.value("applicationId", 0) },
            { "controlCode", launch.value("controlCode", 1) },
            { "applicationType", launch.value("applicationType", 0x10) },
            { "priority", launch.value("priority", 0) },
            { "url", launch.value("url", std::string()) },
            { "boundaries", this->html5Unmanaged ? nlohmann::json::array({ { { "permissionBitmaps", nlohmann::json::array() }, { "managedURLs", nlohmann::json::array({ "invalid.invalid/" }) } } }) : launch.value("boundaries", nlohmann::json::array()) },
        } },
        { "applications", launch.value("applications", nlohmann::json::array()) },
        { "aitSource", launch.value("aitSource", nlohmann::json()) },
        { "originalNetworkId", launch.value("originalNetworkId", (int)this->currentChannel.NetworkID) },
        { "transportStreamId", launch.value("transportStreamId", (int)this->currentChannel.TransportStreamID) },
        { "serviceId", launch.value("serviceId", (int)this->currentService.ServiceID) },
        { "broadcastObjectTypes", broadcastObjectTypes },
        { "keyCodes", keyCodes },
        { "keySetValues", keySetValues },
        { "systemInformation", {
            { "makerid", wstrToUTF8String(NormalizeMakerId(this->GetIniItem(L"Html5MakerId", L"000000")).c_str()) },
            { "browsername", "TVTDataBroadcastingHybrid" },
            { "browserversion", wstrToUTF8String(NormalizeVersionPart(this->GetIniItem(L"Html5BrowserVersion", L"1.0"), L"1.0").c_str()) },
            { "modelname", wstrToUTF8String(NormalizeVersionPart(this->GetIniItem(L"Html5ModelName", L"TVTest"), L"TVTest").c_str()) },
            { "baseurl", bs4k ? "https://arib4k.invalid/" : "" },
        } },
        { "deviceIdentifiers", deviceIdentifiers },
        { "defaultResolution", bs4k ? nlohmann::json{ { "width", 3840 }, { "height", 2160 } } : nlohmann::json{ { "width", 1920 }, { "height", 1080 } } },
        { "rpcUrl", wstrToUTF8String(HTML5_RPC_URL) },
        { "browserVersion", wstrToUTF8String(NormalizeVersionPart(this->GetIniItem(L"Html5BrowserVersion", L"1.0"), L"1.0").c_str()) },
        { "refusedKeys", refusedKeys },
        { "eventMask", this->GetHtml5EventMask() },
        { "fontAssignmentMode", wstrToUTF8String(BroadcastSettings::NormalizeFontAssignmentMode(this->GetIniItem(L"FontAssignmentMode", L"split")).c_str()) },
        { "fontBaseUrl", "https://tvtdatabroadcastinghybrid.invalid/dist/" },
        { "debug", BroadcastSettings::ParseBroadcastBool(this->GetIniItem(L"Html5Debug", L"0"), false) },
    };
    for (auto&& [key, value] : this->ReceiverSettingsJson().items())
    {
        config[key] = value;
    }
    if (this->html5Unmanaged)
    {
        // exitFromManagedState後は放送マネージド状態ではない
        config["app"]["boundaries"] = nlohmann::json::array({ { { "permissionBitmaps", nlohmann::json::array({ 0 }) }, { "managedURLs", nlohmann::json::array({ "unmanaged.invalid" }) } } });
    }
    // </script>などが混ざらないようにJSONとして埋め込む
    return "window.__aribHtml5Config = " + config.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + ";\n";
}

void CDataBroadcastingWV2::LaunchHtml5(const nlohmann::json& launch)
{
    this->DiagLog(L"html5", L"LaunchHtml5 html5Enabled=" + std::to_wstring(this->html5Enabled ? 1 : 0)
        + L" webViewEnvironment=" + std::to_wstring(this->webViewEnvironment ? 1 : 0)
        + L" proxySession=" + std::to_wstring(this->proxySession ? 1 : 0)
        + L" enableNetwork=" + std::to_wstring(this->enableNetwork ? 1 : 0)
        + L" profile=" + utf8StrToWString(launch.value("profile", std::string("hybridcast")).c_str())
        + L" autoStart=" + std::to_wstring(launch.value("autoStart", false) ? 1 : 0)
        + L" url=" + DiagStripUrlUtf8(launch.value("url", std::string())));
    if (!this->html5Enabled || !this->webViewEnvironment)
    {
        this->DiagLog(L"html5", L"LaunchHtml5 aborted (disabled or no environment)");
        return;
    }
    auto url = launch.value("url", std::string());
    {
        auto first = url.find_first_not_of(" \t\r\n");
        auto last = url.find_last_not_of(" \t\r\n");
        url = first == std::string::npos ? std::string() : url.substr(first, last - first + 1);
    }
    if (!(url.starts_with("http://") || url.starts_with("https://")))
    {
        this->m_pApp->AddLog((L"HTML5アプリケーションのURLが不正です: " + utf8StrToWString(url.c_str())).c_str(), TVTest::LOG_TYPE_WARNING);
        return;
    }
    this->m_pApp->AddLog((L"HTML5アプリケーションを起動します: " + utf8StrToWString(url.c_str())).c_str(), TVTest::LOG_TYPE_INFORMATION);
    this->html5Launch = launch;
    // profileとurlは正規化して保持する (以降の判定・UA切替で表記ゆれを出さない)
    this->html5Launch["profile"] = NormalizeProfile(launch.value("profile", std::string("hybridcast")));
    this->html5Launch["url"] = url;
    this->html5Unmanaged = launch.value("unmanaged", false);
    // 毎回読み込む (開発中に差し替えられるように)
    this->html5RuntimeScript.clear();
    {
        auto resourceDirectory = TrimWideSetting(this->GetIniItem(L"ResourceDirectory", this->resourceDirectory.c_str()));
        std::ifstream ifs(std::filesystem::path(resourceDirectory) / L"dist" / L"aribhtml5_runtime.js", std::ios::binary);
        if (ifs)
        {
            this->html5RuntimeScript.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
        }
        if (this->html5RuntimeScript.empty())
        {
            this->m_pApp->AddLog(L"aribhtml5_runtime.jsが見つかりません", TVTest::LOG_TYPE_ERROR);
            return;
        }
    }
    if (!this->html5Controller)
    {
        this->CreateHtml5WebView();
        return;
    }
    this->NavigateHtml5();
}

void CDataBroadcastingWV2::CreateHtml5WebView()
{
    if (this->html5Creating)
    {
        return;
    }
    if (!this->webViewEnvironment)
    {
        this->m_pApp->AddLog(L"HTML5エンジン用WebView2環境がありません", TVTest::LOG_TYPE_ERROR);
        return;
    }
    this->html5Creating = true;
    try
    {
    this->webViewEnvironment->CreateCoreWebView2Controller(this->hMessageWnd, Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
        [this](HRESULT result, ICoreWebView2Controller* controller) -> HRESULT {
        this->html5Creating = false;
        try
        {
        if (FAILED(result) || controller == nullptr || !this->webView || !this->webViewController)
        {
            this->m_pApp->AddLog(L"HTML5エンジン用WebView2を初期化できませんでした", TVTest::LOG_TYPE_ERROR);
            return S_OK;
        }
        this->html5Controller = controller;
        this->html5Controller->get_CoreWebView2(this->html5WebView.put());
        // 表示する前に透過の設定を行う (表示後にWS_EX_LAYEREDを付けると背景が不透明になる)
        this->html5Controller->put_IsVisible(FALSE);
        if (auto controller2 = this->html5Controller.try_query<ICoreWebView2Controller2>())
        {
            COREWEBVIEW2_COLOR c = {};
            controller2->put_DefaultBackgroundColor(c);
        }
        if (!this->html5WebView)
        {
            this->m_pApp->AddLog(L"HTML5エンジン用WebView2を取得できませんでした", TVTest::LOG_TYPE_ERROR);
            this->html5Controller->Close();
            this->html5Controller.reset();
            return S_OK;
        }
        wil::com_ptr<ICoreWebView2Settings> settings;
        this->html5WebView->get_Settings(settings.put());
        if (!settings)
        {
            this->m_pApp->AddLog(L"HTML5エンジン用WebView2設定を取得できませんでした", TVTest::LOG_TYPE_ERROR);
            this->html5WebView.reset();
            this->html5Controller->Close();
            this->html5Controller.reset();
            return S_OK;
        }
        settings->put_IsScriptEnabled(TRUE);
        settings->put_AreDefaultScriptDialogsEnabled(TRUE);
        settings->put_IsWebMessageEnabled(TRUE);
        settings->put_AreDefaultContextMenusEnabled(BroadcastSettings::ParseBroadcastBool(this->GetIniItem(L"Html5Debug", L"0"), false));
        settings->put_IsStatusBarEnabled(FALSE);
        settings->put_IsZoomControlEnabled(FALSE);
        // User-Agentはここでは固定しない。コントローラ再利用時にも
        // 用途 (Hybridcast / BS4K) とini上書きが効くよう、NavigateHtml5で
        // ナビゲーション前に毎回設定し直す。ここでは素のUAだけ保持する
        CaptureBaseUserAgent(this->html5WebView.get());
        if (auto webView3 = this->html5WebView.try_query<ICoreWebView2_3>())
        {
            auto resourceDirectory = TrimWideSetting(this->GetIniItem(L"ResourceDirectory", this->resourceDirectory.c_str()));
            webView3->SetVirtualHostNameToFolderMapping(L"TVTDataBroadcastingHybrid.invalid",
                resourceDirectory.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
        }
        HWND parent = this->hContainerWnd;
        this->webViewController->get_ParentWindow(&parent);
        this->html5Controller->put_ParentWindow(parent);
        // 親に付け替えた後でWebView#1以外のWebView2ウィンドウを探す
        {
            HWND hWnd = nullptr;
            while ((hWnd = FindWindowExW(parent, hWnd, L"Chrome_WidgetWin_0", nullptr)) != nullptr)
            {
                if (hWnd != this->hWebViewWnd)
                {
                    this->hHtml5WebViewWnd = hWnd;
                    break;
                }
            }
        }
        // 最初の描画より前に透過の設定を行う
        if (this->hHtml5WebViewWnd)
        {
            SetWindowLongW(this->hHtml5WebViewWnd, GWL_EXSTYLE, GetWindowLongW(this->hHtml5WebViewWnd, GWL_EXSTYLE) | WS_EX_LAYERED | WS_EX_TRANSPARENT);
            this->html5Layered = true;
        }
        else
        {
            this->m_pApp->AddLog(L"HTML5エンジンのウィンドウが見つかりません", TVTest::LOG_TYPE_WARNING);
        }
        this->UpdateHtml5Bounds();

        EventRegistrationToken token;
        this->html5WebView->AddWebResourceRequestedFilter(L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
        this->html5WebView->add_WebResourceRequested(Callback<ICoreWebView2WebResourceRequestedEventHandler>(
            [this](ICoreWebView2* sender, ICoreWebView2WebResourceRequestedEventArgs* args) -> HRESULT {
            return this->OnHtml5WebResourceRequested(args);
        }).Get(), &token);
        this->html5WebView->add_WebMessageReceived(Callback<ICoreWebView2WebMessageReceivedEventHandler>(
            [this](ICoreWebView2* webview, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
            wil::unique_cotaskmem_string message;
            if (SUCCEEDED(args->get_WebMessageAsJson(message.put())))
            {
                try
                {
                    auto json = nlohmann::json::parse(wstrToUTF8String(message.get()));
                    this->OnHtml5WebMessage(json);
                }
                catch (...)
                {
                }
            }
            return S_OK;
        }).Get(), &token);
        // ステータスバーに読み込み中のHTML5文書を表示する
        this->html5WebView->add_NavigationStarting(Callback<ICoreWebView2NavigationStartingEventHandler>(
            [this](ICoreWebView2* sender, ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
            RunGuarded(this->m_pApp, L"Html5NavigationStarting", [this, args]() {
                wil::unique_cotaskmem_string uri;
                if (args && SUCCEEDED(args->get_Uri(uri.put())))
                {
                    this->DiagLog(L"html5-nav", L"starting " + DiagStripUrl(uri.get()));
                    this->SetHtml5Status(uri.get(), true);
                }
            });
            return S_OK;
        }).Get(), &token);
        this->html5WebView->add_SourceChanged(Callback<ICoreWebView2SourceChangedEventHandler>(
            [this](ICoreWebView2* sender, ICoreWebView2SourceChangedEventArgs* args) -> HRESULT {
            RunGuarded(this->m_pApp, L"Html5SourceChanged", [this]() {
                wil::unique_cotaskmem_string uri;
                if (this->html5WebView && SUCCEEDED(this->html5WebView->get_Source(uri.put())))
                {
                    this->SetHtml5Status(uri.get(), true);
                }
            });
            return S_OK;
        }).Get(), &token);
        this->html5WebView->add_NavigationCompleted(Callback<ICoreWebView2NavigationCompletedEventHandler>(
            [this](ICoreWebView2* sender, ICoreWebView2NavigationCompletedEventArgs* args) -> HRESULT {
            try
            {
            if (!args)
            {
                return S_OK;
            }
            if (!this->html5Layered && this->hHtml5WebViewWnd)
            {
                // 動画ウィンドウと合成させる
                SetWindowLongW(this->hHtml5WebViewWnd, GWL_EXSTYLE, GetWindowLongW(this->hHtml5WebViewWnd, GWL_EXSTYLE) | WS_EX_LAYERED | WS_EX_TRANSPARENT);
                this->html5Layered = true;
            }
            BOOL success = FALSE;
            args->get_IsSuccess(&success);
            COREWEBVIEW2_WEB_ERROR_STATUS navStatus = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
            args->get_WebErrorStatus(&navStatus);
            wil::unique_cotaskmem_string uri;
            std::wstring sourceUri;
            if (this->html5WebView && SUCCEEDED(this->html5WebView->get_Source(uri.put())))
            {
                sourceUri = uri.get();
                this->SetHtml5Status(uri.get(), false);
            }
            this->DiagLog(L"html5-nav", L"completed success=" + std::to_wstring(success ? 1 : 0)
                + L" webErrorStatus=" + std::to_wstring((int)navStatus)
                + L" url=" + DiagStripUrl(sourceUri));
            if (!success && this->html5Active)
            {
                COREWEBVIEW2_WEB_ERROR_STATUS status;
                args->get_WebErrorStatus(&status);
                this->m_pApp->AddLog((L"HTML5アプリケーションの取得に失敗しました (WebErrorStatus=" + std::to_wstring((int)status) + L")").c_str(), TVTest::LOG_TYPE_WARNING);
            }
            }
            catch (const std::exception& e)
            {
                LogCaughtException(this->m_pApp, L"Html5NavigationCompleted", e);
            }
            catch (...)
            {
                LogCaughtUnknownException(this->m_pApp, L"Html5NavigationCompleted");
            }
            return S_OK;
        }).Get(), &token);
        // レンダラープロセス失敗も残す
        this->html5WebView->add_ProcessFailed(Callback<ICoreWebView2ProcessFailedEventHandler>(
            [this](ICoreWebView2* sender, ICoreWebView2ProcessFailedEventArgs* args) -> HRESULT {
            RunGuarded(this->m_pApp, L"Html5ProcessFailed", [this, args]() {
                COREWEBVIEW2_PROCESS_FAILED_KIND kind = COREWEBVIEW2_PROCESS_FAILED_KIND_UNKNOWN_PROCESS_EXITED;
                if (args)
                {
                    args->get_ProcessFailedKind(&kind);
                }
                this->DiagLog(L"html5-nav", L"processFailed kind=" + std::to_wstring((int)kind));
            });
            return S_OK;
        }).Get(), &token);
        // 新しいウィンドウは開かせない
        this->html5WebView->add_NewWindowRequested(Callback<ICoreWebView2NewWindowRequestedEventHandler>(
            [this](ICoreWebView2* sender, ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT {
            if (args)
            {
                args->put_Handled(TRUE);
            }
            return S_OK;
        }).Get(), &token);
        RunGuarded(this->m_pApp, L"CreateHtml5WebView/NavigateHtml5", [this]() {
            this->NavigateHtml5();
        });
        }
        catch (const std::exception& e)
        {
            // 部分初期化のまま再利用されないよう参照を全部戻す
            LogCaughtException(this->m_pApp, L"CreateHtml5WebView", e);
            this->html5WebView.reset();
            if (this->html5Controller)
            {
                this->html5Controller->Close();
                this->html5Controller.reset();
            }
            this->hHtml5WebViewWnd = nullptr;
            this->html5Layered = false;
            this->html5Active = false;
        }
        catch (...)
        {
            LogCaughtUnknownException(this->m_pApp, L"CreateHtml5WebView");
            this->html5WebView.reset();
            if (this->html5Controller)
            {
                this->html5Controller->Close();
                this->html5Controller.reset();
            }
            this->hHtml5WebViewWnd = nullptr;
            this->html5Layered = false;
            this->html5Active = false;
        }
        return S_OK;
    }).Get());
    }
    catch (const std::exception& e)
    {
        this->html5Creating = false;
        LogCaughtException(this->m_pApp, L"CreateHtml5WebView/Start", e);
    }
    catch (...)
    {
        this->html5Creating = false;
        LogCaughtUnknownException(this->m_pApp, L"CreateHtml5WebView/Start");
    }
}

void CDataBroadcastingWV2::NavigateHtml5()
{
    if (!this->html5WebView)
    {
        this->DiagLog(L"html5", L"NavigateHtml5 aborted (no webView)");
        return;
    }
    // ここへ来た時点で明示的な起動意図がある。WebView生成中に
    // サービス更新で立てられた停止フラグ (html5Creating中の
    // OnServiceUpdate) が残っていると、後段のAddScript完了
    // コールバックが無言で破棄され、Navigate自体が実行されず
    // ナビゲーション開始・完了もJSログも残らないままになる。
    // 世代トークンは直後にBumpし直すので、古いコールバックの
    // 無効化は維持される。
    if (this->html5StopRequested)
    {
        this->DiagLog(L"html5", L"NavigateHtml5 clearing stale stopRequested");
        this->html5StopRequested = false;
    }
    // 用途ごとにUser-Agentを設定し直す。コントローラを再利用しても
    // Hybridcast / BS4Kの切替とHtml5UserAgentBS4K等の上書きが効く。
    // put_UserAgentは次回ナビゲーションから有効なため、ここで
    // about:blankと本URLへの遷移より前に設定する
    {
        auto baseUserAgent = CaptureBaseUserAgent(this->webView.get());
        auto profile = NormalizeProfile(this->html5Launch.value("profile", std::string("hybridcast")));
        auto resolvedUserAgent = ResolveHtml5UserAgent(profile, baseUserAgent,
            [this](const wchar_t* key, const wchar_t* def) { return this->GetIniItem(key, def); },
            [this](const std::string& p, const std::wstring& base) { return this->BuildUserAgent(p, base); });
        this->DiagLog(L"html5", L"NavigateHtml5 profile=" + utf8StrToWString(profile.c_str())
            + L" userAgent=" + resolvedUserAgent
            + L" url=" + DiagStripUrlUtf8(this->html5Launch.value("url", std::string())));
        ApplyWebViewUserAgent(this->html5WebView.get(), resolvedUserAgent);
        SyncProxySettingsFromIni(this->proxySession.get(), baseUserAgent,
            [this](const wchar_t* key, const wchar_t* def) { return this->GetIniItem(key, def); },
            [this](const std::string& p, const std::wstring& base) { return this->BuildUserAgent(p, base); });
        wil::com_ptr<ICoreWebView2Settings> settings;
        if (SUCCEEDED(this->html5WebView->get_Settings(settings.put())) && settings)
        {
            settings->put_AreDefaultContextMenusEnabled(BroadcastSettings::ParseBroadcastBool(this->GetIniItem(L"Html5Debug", L"0"), false));
        }
    }
    if (!this->html5ScriptId.empty())
    {
        this->html5WebView->RemoveScriptToExecuteOnDocumentCreated(this->html5ScriptId.c_str());
        this->html5ScriptId.clear();
    }
    auto script = utf8StrToWString((this->BuildHtml5ConfigScript() + this->html5RuntimeScript).c_str());
    if (this->Html5DebugEnabled())
    {
        script = std::wstring(DiagConsoleCaptureScript()) + script;
    }
    auto generation = this->BumpHtml5Generation();
    this->DiagLog(L"html5", L"NavigateHtml5 addScript generation=" + std::to_wstring(generation));
    HRESULT addScriptHr = this->html5WebView->AddScriptToExecuteOnDocumentCreated(script.c_str(), Callback<ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler>(
        [this, generation](HRESULT error, LPCWSTR id) -> HRESULT {
        this->DiagLog(L"html5", L"NavigateHtml5 addScript completed generation=" + std::to_wstring(generation)
            + L" current=" + std::to_wstring(this->html5Generation)
            + L" stopRequested=" + std::to_wstring(this->html5StopRequested ? 1 : 0)
            + L" hr=0x" + [&]() { wchar_t buf[16]{}; swprintf_s(buf, L"%08X", (unsigned)error); return std::wstring(buf); }());
        if (!this->IsCurrentHtml5Generation(generation) || this->html5StopRequested)
        {
            // 生成中に停止・差し替えされた場合は後から表示しない。
            // ただし停止要求が無いのに世代だけ進んだ場合 (サービス更新等) は、
            // 起動意図が残っているので一度だけNavigateをやり直す。
            // 無言破棄するとナビゲーション開始すら起きず原因が追えない。
            if (!this->html5StopRequested && this->html5WebView && !this->html5Active
                && !this->html5Launch.value("url", std::string()).empty())
            {
                this->DiagLog(L"html5", L"NavigateHtml5 retrying after generation bump");
                this->NavigateHtml5();
            }
            return S_OK;
        }
        if (SUCCEEDED(error) && id)
        {
            this->html5ScriptId = id;
        }
        if (!this->html5WebView)
        {
            this->DiagLog(L"html5", L"NavigateHtml5 aborted in callback (no webView)");
            return S_OK;
        }
        auto url = utf8StrToWString(this->html5Launch.value("url", std::string()).c_str());
        this->html5Active = true;
        this->html5KeySet = {};
        // 履歴は消去される (STD-0013 6.1.4.4)。
        // about:blankと本URLを連続Navigateすると本URL側が
        // キャンセルされる環境があるため、本URLへ直接遷移する。
        HRESULT navHr = this->html5WebView->Navigate(url.c_str());
        this->DiagLog(L"html5-nav", L"navigate hr=0x"
            + [&]() { wchar_t buf[16]{}; swprintf_s(buf, L"%08X", (unsigned)navHr); return std::wstring(buf); }()
            + L" url=" + DiagStripUrl(url));
        this->html5Controller->put_IsVisible(TRUE);
        if (this->hHtml5WebViewWnd)
        {
            SetWindowPos(this->hHtml5WebViewWnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        // BMLを隠す (TS処理は継続する)
        if (this->webView)
        {
            this->webView->PostWebMessageAsJson(LR"({"type":"bmlVisibility","visible":false})");
        }
        // 映像オブジェクトが提示されるまでは全画面
        this->invisible = true;
        this->ResizeVideoWindow();
        return S_OK;
    }).Get());
    if (FAILED(addScriptHr))
    {
        this->DiagLog(L"html5", L"NavigateHtml5 addScript start failed hr=0x"
            + [&]() { wchar_t buf[16]{}; swprintf_s(buf, L"%08X", (unsigned)addScriptHr); return std::wstring(buf); }());
    }
}

void CDataBroadcastingWV2::StopHtml5(bool reloadBML)
{
    if (!this->html5Active)
    {
        return;
    }
    this->html5Active = false;
    this->html5Unmanaged = false;
    this->html5LastVideo = nullptr;
    // 各段階を個別分離し、途中例外でもBML表示復帰・Reload・
    // ステータス復帰まで必ず到達させる。
    RunGuarded(this->m_pApp, L"StopHtml5/StopWebView", [this]() {
        if (this->html5WebView)
        {
            this->html5WebView->Stop();
            this->html5WebView->Navigate(L"about:blank");
        }
        if (this->html5Controller)
        {
            this->html5Controller->put_IsVisible(FALSE);
        }
    });
    RunGuarded(this->m_pApp, L"StopHtml5/UpdateCaptionState", [this]() {
        if (this->caption)
        {
            this->UpdateCaptionState(false);
        }
    });
    RunGuarded(this->m_pApp, L"StopHtml5/RestoreMainAudio", [this]() {
        this->RestoreMainAudio();
    });
    RunGuarded(this->m_pApp, L"StopHtml5/Unmute", [this]() {
        if (this->html5Muted)
        {
            this->html5Muted = false;
            this->m_pApp->SetMute(false);
        }
    });
    this->html5Muted = false;
    // BMLの映像位置に戻す
    this->invisible = this->bmlInvisible;
    this->videoRect = this->bmlVideoRect;
    RunGuarded(this->m_pApp, L"StopHtml5/ResizeVideoWindow", [this]() {
        this->ResizeVideoWindow();
    });
    RunGuarded(this->m_pApp, L"StopHtml5/RestoreBmlVisibility", [this]() {
        if (this->webView)
        {
            this->webView->PostWebMessageAsJson(LR"({"type":"bmlVisibility","visible":true})");
            this->webView->PostWebMessageAsJson(LR"({"type":"html5Stopped"})");
        }
    });
    RunGuarded(this->m_pApp, L"StopHtml5/ReloadBml", [this, reloadBML]() {
        if (reloadBML && this->webView)
        {
            // 再選局した直後の状態と同様に動作する
            this->webView->Reload();
        }
    });
    if (reloadBML)
    {
        // BS4K: 再選局と同等なのでAUTOSTARTのアプリケーションを改めて起動する
        this->db4kRunningKey.clear();
        this->db4kWaitingEntry.clear();
    }
    // ステータス表示をBMLに戻す (次のBML文書遷移で更新される)
    RunGuarded(this->m_pApp, L"StopHtml5/RestoreStatus", [this]() {
        if (this->status.html5)
        {
            this->status.html5 = false;
            this->status.url.clear();
            this->status.loading = false;
            this->status.receiving = false;
            this->m_pApp->StatusItemNotify(1, TVTest::STATUS_ITEM_NOTIFY_REDRAW);
        }
    });
    this->status.html5 = false;
    RunGuarded(this->m_pApp, L"StopHtml5/Log", [this]() {
        this->m_pApp->AddLog(L"HTML5アプリケーションを終了しました", TVTest::LOG_TYPE_INFORMATION);
    });
}

void CDataBroadcastingWV2::SetHtml5Status(LPCWSTR uri, bool loading)
{
    if (!this->html5Active)
    {
        return;
    }
    std::wstring url = uri ? uri : L"";
    // about:blankなどは無視する
    if (url.empty() || url.compare(0, 6, L"about:") == 0)
    {
        return;
    }
    // 仮想ホスト (BS4K) はパスのみ表示する
    for (auto host : { L"https://arib4k.invalid", L"https://tvtdatabroadcastinghybrid.invalid" })
    {
        if (url.compare(0, wcslen(host), host) == 0)
        {
            url = url.substr(wcslen(host));
            break;
        }
    }
    if (this->status.url == url && this->status.loading == loading && this->status.html5)
    {
        return;
    }
    this->status.url = url;
    this->status.loading = loading;
    this->status.receiving = false;
    this->status.html5 = true;
    this->m_pApp->StatusItemNotify(1, TVTest::STATUS_ITEM_NOTIFY_REDRAW);
}

void CDataBroadcastingWV2::UpdateHtml5Bounds()
{
    if (!this->html5Controller || !this->webViewController)
    {
        return;
    }
    HWND parent = nullptr;
    if (SUCCEEDED(this->webViewController->get_ParentWindow(&parent)))
    {
        HWND current = nullptr;
        if (SUCCEEDED(this->html5Controller->get_ParentWindow(&current)) && current != parent)
        {
            this->html5Controller->put_ParentWindow(parent);
        }
    }
    RECT rect;
    if (FAILED(this->webViewController->get_Bounds(&rect)))
    {
        return;
    }
    // viewportの解像度をアスペクト比を維持して拡大縮小する
    auto width = rect.right - rect.left;
    auto height = rect.bottom - rect.top;
    if (width <= 0 || height <= 0 || this->html5DocWidth <= 0 || this->html5DocHeight <= 0)
    {
        return;
    }
    double scale = std::min((double)width / this->html5DocWidth, (double)height / this->html5DocHeight);
    int w = (int)std::round(this->html5DocWidth * scale);
    int h = (int)std::round(this->html5DocHeight * scale);
    RECT bounds{};
    bounds.left = rect.left + (width - w) / 2;
    bounds.top = rect.top + (height - h) / 2;
    bounds.right = bounds.left + w;
    bounds.bottom = bounds.top + h;
    bool boundsChanged = memcmp(&bounds, &this->html5Bounds, sizeof(RECT)) != 0;
    if (boundsChanged)
    {
        this->html5Bounds = bounds;
        this->html5Controller->put_Bounds(bounds);
    }
    this->html5Controller->put_ZoomFactor(scale);
    if (this->html5Scale != scale)
    {
        this->html5Scale = scale;
        // 表示位置・倍率が変わったので映像の位置を計算し直す (最大化など)
        this->ApplyHtml5Video();
    }
    else if (boundsChanged)
    {
        this->ApplyHtml5Video();
    }
    if (this->hHtml5WebViewWnd && this->html5Active)
    {
        SetWindowPos(this->hHtml5WebViewWnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
}

void CDataBroadcastingWV2::PostToHtml5(const nlohmann::json& message)
{
    if (this->html5WebView && this->html5Active)
    {
        this->html5WebView->PostWebMessageAsJson(utf8StrToWString(SafeJsonDump(message).c_str()).c_str());
    }
}

void CDataBroadcastingWV2::OnHtml5WebMessage(const nlohmann::json& a)
{
    auto type = a.value("type", std::string());
    if (type == "diagLog")
    {
        this->DiagLog(L"html5-js", utf8StrToWString(a.value("text", std::string()).c_str()));
        return;
    }
    if (!this->html5Active)
    {
        return;
    }
    if (type == "html5Video")
    {
        this->html5LastVideo = a;
        this->ApplyHtml5Video();
    }
    else if (type == "html5Viewport")
    {
        auto w = a.value("width", 1920);
        auto h = a.value("height", 1080);
        if (w > 0 && h > 0 && (w != this->html5DocWidth || h != this->html5DocHeight))
        {
            this->html5DocWidth = w;
            this->html5DocHeight = h;
            this->UpdateHtml5Bounds();
        }
    }
    else if (type == "html5KeySet")
    {
        auto&& g = a["groups"];
        if (g.is_object())
        {
            this->html5KeySet.red = g.value("RED", false);
            this->html5KeySet.green = g.value("GREEN", false);
            this->html5KeySet.yellow = g.value("YELLOW", false);
            this->html5KeySet.blue = g.value("BLUE", false);
            this->html5KeySet.navigation = g.value("NAVIGATION", false);
            this->html5KeySet.numeric = g.value("NUMERIC", false);
            this->html5KeySet.vcr = g.value("VCR", false);
            this->html5KeySet.dbutton = g.value("DBUTTON", false);
        }
    }
    else if (type == "html5KeyUnhandled")
    {
        auto name = a.value("name", std::string());
        if (name == "VK_BACK" && a.value("default", false))
        {
            BOOL canGoBack = FALSE;
            if (this->html5WebView && SUCCEEDED(this->html5WebView->get_CanGoBack(&canGoBack)) && canGoBack)
            {
                this->html5WebView->GoBack();
            }
        }
    }
    else if (type == "html5Tune")
    {
        this->TuneToService(a.value("originalNetworkId", 0), a.value("transportStreamId", 0), a.value("serviceId", 0));
    }
    else if (type == "html5Destroy")
    {
        this->StopHtml5(true);
    }
    else if (type == "html5LaunchDataBroadcasting")
    {
        this->StopHtml5(true);
    }
    else if (type == "html5Replace")
    {
        // BML側でAITを取得して起動し直す
        if (this->webView)
        {
            nlohmann::json msg{
                { "type", "html5Replace" },
                { "organizationId", a.value("organizationId", 0) },
                { "applicationId", a.value("applicationId", 0) },
                { "aitUrl", a.contains("aitUrl") ? a["aitUrl"] : nlohmann::json() },
            };
            this->webView->PostWebMessageAsJson(utf8StrToWString(SafeJsonDump(msg).c_str()).c_str());
        }
    }
    else if (type == "html5ExitManaged")
    {
        auto url = a.value("url", std::string());
        if (url.starts_with("http://") || url.starts_with("https://"))
        {
            this->html5Launch["url"] = url;
            this->html5Unmanaged = true;
            this->NavigateHtml5();
        }
        else
        {
            this->StopHtml5(true);
        }
    }
    else if (type == "html5Caption")
    {
        this->SetCaptionState(a.value("visible", false));
    }
    else if (type == "html5CompanionMessage")
    {
        this->BroadcastCompanion(a.value("data", nlohmann::json::object()));
    }
}

bool CDataBroadcastingWV2::OnHtml5Command(int ID)
{
    const char* name = nullptr;
    bool inKeySet = false;
    LPCWSTR fallbackCommand = nullptr;
    auto&& k = this->html5KeySet;
    switch (ID)
    {
    case IDC_KEY_UP: name = "VK_UP"; inKeySet = k.navigation; break;
    case IDC_KEY_DOWN: name = "VK_DOWN"; inKeySet = k.navigation; break;
    case IDC_KEY_LEFT: name = "VK_LEFT"; inKeySet = k.navigation; break;
    case IDC_KEY_RIGHT: name = "VK_RIGHT"; inKeySet = k.navigation; break;
    case IDC_KEY_ENTER: name = "VK_ENTER"; inKeySet = k.navigation; break;
    case IDC_KEY_BACK: name = "VK_BACK"; inKeySet = k.navigation; break;
    case IDC_KEY_RED: name = "VK_RED"; inKeySet = k.red; break;
    case IDC_KEY_GREEN: name = "VK_GREEN"; inKeySet = k.green; break;
    case IDC_KEY_YELLOW: name = "VK_YELLOW"; inKeySet = k.yellow; break;
    case IDC_KEY_BLUE: name = "VK_BLUE"; inKeySet = k.blue; break;
    case IDC_KEY_0: name = "VK_0"; inKeySet = k.numeric; break;
    case IDC_KEY_1: name = "VK_1"; inKeySet = k.numeric; fallbackCommand = L"Channel1"; break;
    case IDC_KEY_2: name = "VK_2"; inKeySet = k.numeric; fallbackCommand = L"Channel2"; break;
    case IDC_KEY_3: name = "VK_3"; inKeySet = k.numeric; fallbackCommand = L"Channel3"; break;
    case IDC_KEY_4: name = "VK_4"; inKeySet = k.numeric; fallbackCommand = L"Channel4"; break;
    case IDC_KEY_5: name = "VK_5"; inKeySet = k.numeric; fallbackCommand = L"Channel5"; break;
    case IDC_KEY_6: name = "VK_6"; inKeySet = k.numeric; fallbackCommand = L"Channel6"; break;
    case IDC_KEY_7: name = "VK_7"; inKeySet = k.numeric; fallbackCommand = L"Channel7"; break;
    case IDC_KEY_8: name = "VK_8"; inKeySet = k.numeric; fallbackCommand = L"Channel8"; break;
    case IDC_KEY_9: name = "VK_9"; inKeySet = k.numeric; fallbackCommand = L"Channel9"; break;
    case IDC_KEY_10: name = "VK_10"; inKeySet = k.numeric; fallbackCommand = L"Channel10"; break;
    case IDC_KEY_11: name = "VK_11"; inKeySet = k.numeric; fallbackCommand = L"Channel11"; break;
    case IDC_KEY_12: name = "VK_12"; inKeySet = k.numeric; fallbackCommand = L"Channel12"; break;
    case IDC_KEY_D:
    case IDC_KEY_D_OR_ENABLE_PLUGIN:
        name = "VK_DBUTTON";
        inKeySet = k.dbutton;
        if (!inKeySet)
        {
            // dボタン: データ放送 (BML) に戻る
            this->StopHtml5(true);
            return true;
        }
        break;
    case IDC_KEY_DEVTOOL:
        if (this->html5WebView)
        {
            this->html5WebView->OpenDevToolsWindow();
        }
        return true;
    case IDC_KEY_RELOAD:
        if (this->html5WebView)
        {
            // iniのUser-Agent上書き変更も再読み込みで反映する
            auto profile = NormalizeProfile(this->html5Launch.value("profile", std::string("hybridcast")));
            ApplyWebViewUserAgent(this->html5WebView.get(), ResolveHtml5UserAgent(profile, CaptureBaseUserAgent(this->webView.get()),
                [this](const wchar_t* key, const wchar_t* def) { return this->GetIniItem(key, def); },
                [this](const std::string& p, const std::wstring& base) { return this->BuildUserAgent(p, base); }));
            this->html5WebView->Reload();
        }
        return true;
    default:
        return false;
    }
    if (inKeySet)
    {
        this->PostToHtml5({ { "type", "key" }, { "name", name }, { "action", "press" } });
    }
    else if (fallbackCommand && this->useTVTestChannelCommand)
    {
        this->m_pApp->DoCommand(fallbackCommand);
    }
    return true;
}

void CDataBroadcastingWV2::LoadHtml5Storage()
{
    if (this->html5StorageLoaded)
    {
        return;
    }
    this->html5StorageLoaded = true;
    // 共通・事業者専用・証明書領域を分けて保存する。証明書ファイル由来の
    // 項目は証明書領域として読み、キー名では判定しない。
    const struct { const wchar_t* name; Html5StorageArea area; } files[] = {
        { L"aribhtml5_storage.json", Html5StorageArea::Common },
        { L"aribhtml5_storage_local.json", Html5StorageArea::Local },
        { L"aribhtml5_storage_cert.json", Html5StorageArea::Cert },
    };
    for (auto&& file : files)
    {
        nlohmann::json json;
        bool existed = false;
        if (!this->ReadJsonFileWithCorruptBackup(
                std::filesystem::path(this->baseDirectory) / file.name, json, existed)
            || !json.is_object())
        {
            continue;
        }
        for (auto&& [k, v] : json.items())
        {
            if (v.is_string())
            {
                this->SetHtml5StorageEntry(k, v.get<std::string>(), file.area);
            }
        }
    }
}

void CDataBroadcastingWV2::SaveHtml5Storage()
{
    nlohmann::json common = nlohmann::json::object();
    nlohmann::json local = nlohmann::json::object();
    nlohmann::json cert = nlohmann::json::object();
    for (auto&& [k, v] : this->html5Storage)
    {
        auto area = this->ClassifyHtml5StorageKey(k, "");
        auto it = this->html5StorageAreas.find(k);
        if (it != this->html5StorageAreas.end())
        {
            area = it->second;
        }
        if (area == Html5StorageArea::Cert)
        {
            cert[k] = v;
        }
        else if (area == Html5StorageArea::Local)
        {
            local[k] = v;
        }
        else if (area != Html5StorageArea::Volatile)
        {
            common[k] = v;
        }
    }
    this->WriteTextFileAtomically(
        std::filesystem::path(this->baseDirectory) / L"aribhtml5_storage.json", SafeJsonDump(common));
    this->WriteTextFileAtomically(
        std::filesystem::path(this->baseDirectory) / L"aribhtml5_storage_local.json", SafeJsonDump(local));
    this->WriteTextFileAtomically(
        std::filesystem::path(this->baseDirectory) / L"aribhtml5_storage_cert.json", SafeJsonDump(cert));
}

nlohmann::json CDataBroadcastingWV2::HandleHtml5NativeRPC(const std::string& method, const nlohmann::json& params, bool& handled)
{
    handled = true;
    if (method == "storageGet" || method == "storageSet" || method == "storageRemove")
    {
        this->LoadHtml5Storage();
        auto key = params.value("key", std::string());
        std::string scoped = key;
        // 事業者専用領域はoriginごとに分ける
        if (key.starts_with("_wlocal") || key.starts_with("_local"))
        {
            scoped = std::to_string(this->currentChannel.NetworkID) + ":" + key;
        }
        if (method == "storageGet")
        {
            auto value = this->GetHtml5StorageEntry(scoped);
            if (!value)
            {
                if (key == "_prefecture" || key == "_regioncode" || key == "_zipcode")
                {
                    return "";
                }
                return nullptr;
            }
            return *value;
        }
        if (method == "storageSet")
        {
            auto value = params.value("value", std::string());
            // TR-B39 表10-8 (greg/ureg: 512B)
            if ((key.starts_with("greg") || key.starts_with("ureg")) && value.size() > 512 * 3)
            {
                return "quota";
            }
            this->SetHtml5StorageEntry(scoped, value,
                this->ClassifyHtml5StorageKey(scoped, params.value("area", std::string())));
        }
        else
        {
            this->RemoveHtml5StorageEntry(scoped);
        }
        if (!key.starts_with("greg") && !key.starts_with("ureg"))
        {
            this->SaveHtml5Storage();
        }
        return true;
    }
    if (method == "reservationList")
    {
        this->LoadReservations();
        std::lock_guard<std::mutex> lock(this->reservationsMutex);
        return this->reservations;
    }
    if (method == "reservationReplace")
    {
        this->ReplaceReservations(params.value("reservations", nlohmann::json::array()));
        std::lock_guard<std::mutex> lock(this->reservationsMutex);
        return this->reservations;
    }
    if (method == "getBrowserVersion")
    {
        return wstrToUTF8String(NormalizeVersionPart(this->GetIniItem(L"Html5BrowserVersion", L"1.0"), L"1.0").c_str());
    }
    if (method == "getEventMask")
    {
        return this->GetHtml5EventMask();
    }
    if (method == "getCASystemId")
    {
        return this->GetCASystemId();
    }
    if (method == "isCommonEvent")
    {
        return false;
    }
    if (method == "confirmIPNetwork")
    {
        bool result = this->proxySession != nullptr && this->enableNetwork;
        this->DiagLog(L"network", L"confirmIPNetwork=" + std::to_wstring(result ? 1 : 0)
            + L" proxySession=" + std::to_wstring(this->proxySession ? 1 : 0)
            + L" enableNetwork=" + std::to_wstring(this->enableNetwork ? 1 : 0));
        return result;
    }
    if (method == "storeDataResource")
    {
        return true;
    }
    if (method == "db4kList")
    {
        // デバッグ用: dantto4kが保持しているファイル一覧
        return this->ListDB4KFiles();
    }
    handled = false;
    return nullptr;
}

static HRESULT CreateJsonResponse(ICoreWebView2Environment* env, const std::string& body, ICoreWebView2WebResourceResponse** response)
{
    wil::com_ptr<IStream> stm;
    auto hGlobal = GlobalAlloc(GMEM_MOVEABLE | GMEM_NODISCARD, std::max<size_t>(body.size(), 1));
    if (!hGlobal)
    {
        return E_OUTOFMEMORY;
    }
    auto mem = GlobalLock(hGlobal);
    memcpy(mem, body.data(), body.size());
    GlobalUnlock(hGlobal);
    HRESULT hr = CreateStreamOnHGlobal(hGlobal, TRUE, stm.put());
    if (FAILED(hr))
    {
        GlobalFree(hGlobal);
        return hr;
    }
    ULARGE_INTEGER size;
    size.QuadPart = body.size();
    stm->SetSize(size);
    return env->CreateWebResourceResponse(stm.get(), 200, L"OK", L"Content-Type: application/json; charset=utf-8\nAccess-Control-Allow-Origin: *\nCache-Control: no-store", response);
}

HRESULT CDataBroadcastingWV2::OnHtml5WebResourceRequested(ICoreWebView2WebResourceRequestedEventArgs* args)
{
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
    if (!this->webViewEnvironment)
    {
        return S_OK;
    }
    auto env = this->webViewEnvironment;
    if (!_wcsnicmp(uri.get(), HTML5_RPC_URL, wcslen(HTML5_RPC_URL)))
    {
        wil::unique_cotaskmem_string method;
        request->get_Method(method.put());
        if (_wcsicmp(method.get(), L"POST"))
        {
            // CORSのpreflightなど
            wil::com_ptr<ICoreWebView2WebResourceResponse> response;
            if (SUCCEEDED(env->CreateWebResourceResponse(nullptr, 204, L"No Content", L"Access-Control-Allow-Origin: *\nAccess-Control-Allow-Methods: POST\nAccess-Control-Allow-Headers: Content-Type", response.put())))
            {
                args->put_Response(response.get());
            }
            return S_OK;
        }
        std::string body;
        wil::com_ptr<IStream> content;
        if (SUCCEEDED(request->get_Content(content.put())) && content)
        {
            STATSTG statstg = {};
            if (SUCCEEDED(content->Stat(&statstg, STATFLAG_NONAME)) && statstg.cbSize.QuadPart < 16 * 1024 * 1024)
            {
                body.resize((size_t)statstg.cbSize.QuadPart);
                ULONG read = 0;
                content->Read(body.data(), (ULONG)body.size(), &read);
                body.resize(read);
            }
        }
        nlohmann::json req;
        try
        {
            req = nlohmann::json::parse(body);
        }
        catch (...)
        {
            req = nlohmann::json::object();
        }
        auto rpcMethod = req.value("method", std::string());
        auto params = req.contains("params") ? req["params"] : nlohmann::json();
        bool handled = false;
        auto result = this->HandleHtml5NativeRPC(rpcMethod, params, handled);
        if (handled || !this->webView || !this->html5Active)
        {
            wil::com_ptr<ICoreWebView2WebResourceResponse> response;
            if (SUCCEEDED(CreateJsonResponse(env.get(), nlohmann::json{ { "result", result } }.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), response.put())))
            {
                args->put_Response(response.get());
            }
            return S_OK;
        }
        // BML側 (web-bml) で処理する
        wil::com_ptr<ICoreWebView2Deferral> deferral;
        args->GetDeferral(deferral.put());
        nlohmann::json msg{ { "type", "rpc" }, { "method", rpcMethod }, { "params", params } };
        auto script = L"JSON.stringify(window.sendMessage(" + utf8StrToWString(msg.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace).c_str()) + L"))";
        hr = this->webView->ExecuteScript(script.c_str(), Callback<ICoreWebView2ExecuteScriptCompletedHandler>(
            [env, deferral, args = wil::com_ptr<ICoreWebView2WebResourceRequestedEventArgs>(args)](HRESULT error, LPCWSTR resultObjectAsJson) -> HRESULT {
            nlohmann::json result;
            if (SUCCEEDED(error) && resultObjectAsJson)
            {
                try
                {
                    // JSON.stringifyの結果 (文字列) がJSONとして返される
                    auto str = nlohmann::json::parse(wstrToUTF8String(resultObjectAsJson));
                    if (str.is_string())
                    {
                        auto reply = nlohmann::json::parse(str.get<std::string>());
                        if (reply.is_object() && reply.contains("result"))
                        {
                            result = reply["result"];
                        }
                    }
                }
                catch (...)
                {
                }
            }
            wil::com_ptr<ICoreWebView2WebResourceResponse> response;
            if (SUCCEEDED(CreateJsonResponse(env.get(), nlohmann::json{ { "result", result } }.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), response.put())))
            {
                args->put_Response(response.get());
            }
            deferral->Complete();
            return S_OK;
        }).Get());
        if (FAILED(hr))
        {
            deferral->Complete();
        }
        return S_OK;
    }
    // BS4K: 放送で伝送されるファイル
    if (!_wcsnicmp(uri.get(), L"https://arib4k.invalid/", wcslen(L"https://arib4k.invalid/")))
    {
        std::wstring path(uri.get() + wcslen(L"https://arib4k.invalid"));
        if (this->RespondDB4KFile(args, path))
        {
            return S_OK;
        }
        // まだ受信していないファイルは受信されるまで待つ (受信機はキャッシュに揃うまで待つ)
        wil::com_ptr<ICoreWebView2Deferral> deferral;
        if (SUCCEEDED(args->GetDeferral(deferral.put())))
        {
            this->db4kPending.push_back({ wil::com_ptr<ICoreWebView2WebResourceRequestedEventArgs>(args), deferral, path, GetTickCount64() + (ULONGLONG)this->GetDB4KPendingTimeoutMs() });
            return S_OK;
        }
        wil::com_ptr<ICoreWebView2WebResourceResponse> response;
        if (SUCCEEDED(env->CreateWebResourceResponse(nullptr, 404, L"Not Found", L"", response.put())))
        {
            args->put_Response(response.get());
        }
        return S_OK;
    }
    if (!_wcsnicmp(uri.get(), L"about:", 6) || !_wcsnicmp(uri.get(), L"data:", 5) || !_wcsnicmp(uri.get(), L"blob:", 5))
    {
        return S_OK;
    }
    // 通信が無効の場合は外部へのリクエストを全てブロックする
    if (!(this->proxySession && this->enableNetwork))
    {
        this->DiagLog(L"network", L"html5 request blocked proxySession=" + std::to_wstring(this->proxySession ? 1 : 0)
            + L" enableNetwork=" + std::to_wstring(this->enableNetwork ? 1 : 0)
            + L" url=" + DiagStripUrl(uri.get()));
        wil::com_ptr<ICoreWebView2WebResourceResponse> response;
        if (SUCCEEDED(env->CreateWebResourceResponse(nullptr, 403, L"Blocked", L"", response.put())))
        {
            args->put_Response(response.get());
        }
    }
    return S_OK;
}

// ---------------------------------------------------------------
// BS4K (BonDriver_dantto4kのDB4K_* API)
// ---------------------------------------------------------------

struct DB4KAppInfo
{
    uint16_t applicationType;
    uint32_t organizationId;
    uint16_t applicationId;
    uint8_t controlCode;
    char entryPointUrl[512];
    int valid;
};

typedef void(__stdcall* DB4K_SetCallbackFunc)(void(*cb)(int event, void* userData), void* userData);
typedef int(__stdcall* DB4K_GetApplicationInfoFunc)(DB4KAppInfo* info);
typedef int(__stdcall* DB4K_GetFileByPathFunc)(const char* path, uint8_t* buffer, uint32_t* size);
typedef int(__stdcall* DB4K_GetFileContentTypeFunc)(const char* path, char* buffer, uint32_t bufferSize);
typedef int(__stdcall* DB4K_ListFilesFunc)(char* buffer, uint32_t* size);

static struct
{
    HMODULE module = nullptr;
    DB4K_SetCallbackFunc setCallback = nullptr;
    DB4K_GetApplicationInfoFunc getApplicationInfo = nullptr;
    DB4K_GetFileByPathFunc getFileByPath = nullptr;
    DB4K_GetFileContentTypeFunc getFileContentType = nullptr;
    DB4K_ListFilesFunc listFiles = nullptr;
} g_db4k;

static bool LoadDB4K()
{
    // モジュールが無い環境で毎秒EnumProcessModules+全モジュールへの
    // GetProcAddressを繰り返さない。見つからない結果は60秒キャッシュし、
    // 見つかった場合は従来どおり毎回確認する (差し替え追従のため)。
    static std::atomic<ULONGLONG> lastMissTick{ 0 };
    if (!g_db4k.module)
    {
        ULONGLONG tick = GetTickCount64();
        ULONGLONG last = lastMissTick.load(std::memory_order_relaxed);
        if (last != 0 && tick - last < 60000)
        {
            return false;
        }
    }
    // TVTestが読み込んでいるBonDriverを使う (二重に読み込まない)
    HMODULE modules[] = {
        GetModuleHandleW(L"BonDriver_dantto4k.dll"),
    };
    HMODULE module = nullptr;
    for (auto m : modules)
    {
        if (m && GetProcAddress(m, "DB4K_GetApplicationInfo"))
        {
            module = m;
            break;
        }
    }
    if (!module)
    {
        // 名前を変えている場合
        HMODULE list[1024];
        DWORD needed = 0;
        if (EnumProcessModules(GetCurrentProcess(), list, sizeof(list), &needed))
        {
            for (DWORD i = 0; i < needed / sizeof(HMODULE) && i < _countof(list); i++)
            {
                if (GetProcAddress(list[i], "DB4K_GetApplicationInfo") && GetProcAddress(list[i], "DB4K_GetFileByPath"))
                {
                    module = list[i];
                    break;
                }
            }
        }
    }
    if (module != g_db4k.module)
    {
        g_db4k.module = module;
        g_db4k.setCallback = module ? (DB4K_SetCallbackFunc)GetProcAddress(module, "DB4K_SetCallback") : nullptr;
        g_db4k.getApplicationInfo = module ? (DB4K_GetApplicationInfoFunc)GetProcAddress(module, "DB4K_GetApplicationInfo") : nullptr;
        g_db4k.getFileByPath = module ? (DB4K_GetFileByPathFunc)GetProcAddress(module, "DB4K_GetFileByPath") : nullptr;
        g_db4k.getFileContentType = module ? (DB4K_GetFileContentTypeFunc)GetProcAddress(module, "DB4K_GetFileContentType") : nullptr;
        g_db4k.listFiles = module ? (DB4K_ListFilesFunc)GetProcAddress(module, "DB4K_ListFiles") : nullptr;
    }
    if (!module)
    {
        lastMissTick.store(GetTickCount64(), std::memory_order_relaxed);
    }
    return g_db4k.getApplicationInfo && g_db4k.getFileByPath;
}

static HWND g_db4kNotifyWnd = nullptr;
static std::atomic<int> g_db4kPendingEvents = 0;

static void DB4KCallback(int event, void* userData)
{
    // dantto4kのスレッドから呼ばれる
    // 0: AitUpdated, 1: DirectoryUpdated, 2: FileUpdated, 3: ContentReset
    g_db4kPendingEvents |= 1 << event;
    if (g_db4kNotifyWnd)
    {
        PostMessageW(g_db4kNotifyWnd, WM_APP_DB4K, 0, 0);
    }
}

static std::wstring GuessContentType(const std::string& path)
{
    auto dot = path.find_last_of('.');
    std::string ext = dot == std::string::npos ? "" : path.substr(dot + 1);
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    static const std::unordered_map<std::string, const wchar_t*> types{
        { "html", L"text/html; charset=utf-8" }, { "htm", L"text/html; charset=utf-8" },
        { "js", L"text/javascript; charset=utf-8" }, { "css", L"text/css; charset=utf-8" },
        { "json", L"application/json" }, { "xml", L"application/xml" },
        { "png", L"image/png" }, { "jpg", L"image/jpeg" }, { "jpeg", L"image/jpeg" },
        { "gif", L"image/gif" }, { "svg", L"image/svg+xml" }, { "webp", L"image/webp" },
        { "woff", L"font/woff" }, { "woff2", L"font/woff2" }, { "ttf", L"font/ttf" },
        { "mp3", L"audio/mpeg" }, { "aac", L"audio/aac" }, { "mp4", L"video/mp4" },
        { "ttml", L"application/ttml+xml" },
    };
    auto it = types.find(ext);
    return it == types.end() ? L"application/octet-stream" : it->second;
}

bool CDataBroadcastingWV2::GetDB4KFile(LPCWSTR path, std::vector<BYTE>& data, std::wstring& contentType)
{
    if (!LoadDB4K())
    {
        return false;
    }
    auto p = wstrToUTF8String(path);
    auto q = p.find_first_of("?#");
    if (q != std::string::npos)
    {
        p.resize(q);
    }
    // %エスケープを戻す
    std::string decoded;
    for (size_t i = 0; i < p.size(); i++)
    {
        if (p[i] == '%' && i + 2 < p.size() && isxdigit((unsigned char)p[i + 1]) && isxdigit((unsigned char)p[i + 2]))
        {
            decoded += (char)std::stoi(p.substr(i + 1, 2), nullptr, 16);
            i += 2;
        }
        else
        {
            decoded += p[i];
        }
    }
    // ファイル一覧が取れる場合は、完全一致かセグメント境界の一意な
    // 接尾一致だけを採用し、同名ファイルの取り違えを防ぐ
    if (g_db4k.listFiles)
    {
        uint32_t listSize = 0;
        if (g_db4k.listFiles(nullptr, &listSize) && listSize > 0 && listSize < 16 * 1024 * 1024)
        {
            std::string list(listSize, '\0');
            if (g_db4k.listFiles(list.data(), &listSize))
            {
                list.resize(listSize);
                auto chosen = this->ChooseUniqueDB4KFile(list, decoded);
                if (!chosen)
                {
                    return false;
                }
                uint32_t size = 0;
                if (!g_db4k.getFileByPath(chosen->c_str(), nullptr, &size))
                {
                    return false;
                }
                data.resize(size);
                if (!g_db4k.getFileByPath(chosen->c_str(), data.data(), &size))
                {
                    return false;
                }
                data.resize(size);
                contentType = GuessContentType(*chosen);
                char type[256] = {};
                if (g_db4k.getFileContentType && g_db4k.getFileContentType(chosen->c_str(), type, sizeof(type)) && type[0])
                {
                    contentType = utf8StrToWString(type);
                    if (contentType.starts_with(L"text/") && contentType.find(L"charset") == std::wstring::npos)
                    {
                        contentType += L"; charset=utf-8";
                    }
                }
                return true;
            }
        }
    }
    // 一覧が無い場合のみ従来の階層削りで探す
    std::vector<std::string> candidates;
    std::string rest = decoded;
    while (!rest.empty())
    {
        candidates.push_back(rest);
        if (rest[0] == '/')
        {
            candidates.push_back(rest.substr(1));
        }
        auto slash = rest.find('/', 1);
        if (slash == std::string::npos)
        {
            break;
        }
        rest = rest.substr(slash);
    }
    for (auto&& c : candidates)
    {
        uint32_t size = 0;
        if (!g_db4k.getFileByPath(c.c_str(), nullptr, &size))
        {
            continue;
        }
        data.resize(size);
        if (!g_db4k.getFileByPath(c.c_str(), data.data(), &size))
        {
            continue;
        }
        data.resize(size);
        contentType = GuessContentType(c);
        char type[256] = {};
        if (g_db4k.getFileContentType && g_db4k.getFileContentType(c.c_str(), type, sizeof(type)) && type[0])
        {
            contentType = utf8StrToWString(type);
            if (contentType.starts_with(L"text/") && contentType.find(L"charset") == std::wstring::npos)
            {
                contentType += L"; charset=utf-8";
            }
        }
        return true;
    }
    return false;
}

void CDataBroadcastingWV2::CheckDB4K()
{
    this->ProcessDB4KPending();
    if (!this->html5Enabled || !this->webViewEnvironment || !LoadDB4K())
    {
        return;
    }
    if (g_db4k.setCallback && g_db4kNotifyWnd != this->hMessageWnd)
    {
        g_db4kNotifyWnd = this->hMessageWnd;
        g_db4k.setCallback(DB4KCallback, this);
    }
    {
        static bool abiChecked = false;
        if (!abiChecked)
        {
            abiChecked = true;
            std::string report;
            HMODULE module = GetModuleHandleW(L"BonDriver_dantto4k.dll");
            if (module && !this->CheckDB4KModuleAbi(module, report))
            {
                this->m_pApp->AddLog((L"BS4K連携モジュールのABI確認に失敗しました: "
                    + utf8StrToWString(report.c_str())).c_str(), TVTest::LOG_TYPE_WARNING);
            }
        }
    }
    int events = g_db4kPendingEvents.exchange(0);
    DB4KAppInfo info = {};
    bool valid = g_db4k.getApplicationInfo(&info) && info.valid;
    std::string key = valid ? std::to_string(info.organizationId) + "." + std::to_string(info.applicationId) + ":" + info.entryPointUrl : "";
    if (this->html5Active && NormalizeProfile(this->html5Launch.value("profile", std::string())) == "bs4k")
    {
        // KILLまたはAITが無くなった場合は終了 (TR-B39 表11-1)
        if (!valid || info.controlCode == 0x04 || key != this->db4kRunningKey)
        {
            this->db4kRunningKey.clear();
            this->StopHtml5(false);
        }
        else if (events & ((1 << 2) | (1 << 1)))
        {
            this->PostToHtml5({ { "type", "cacheEvent" }, { "path", "/" }, { "event", "updated" } });
        }
        if (this->html5Active || !valid)
        {
            return;
        }
    }
    if (!valid || info.controlCode != 0x01 || (info.applicationType != 0x0011 && info.applicationType != 0x0010))
    {
        return;
    }
    if (this->html5Active || key == this->db4kRunningKey)
    {
        return;
    }
    std::string entry = info.entryPointUrl;
    std::string url;
    if (entry.starts_with("http://") || entry.starts_with("https://"))
    {
        // protocol_id=0x0003
        url = entry;
    }
    else
    {
        // protocol_id=0x0005 (MMTで伝送)
        // エントリが揃うまで待つ
        std::vector<BYTE> data;
        std::wstring contentType;
        if (!this->GetDB4KFile(utf8StrToWString(("/" + entry).c_str()).c_str(), data, contentType))
        {
            if (this->db4kWaitingEntry != entry && g_db4k.listFiles)
            {
                this->db4kWaitingEntry = entry;
                uint32_t size = 0;
                g_db4k.listFiles(nullptr, &size);
                std::string list(size, '\0');
                g_db4k.listFiles(list.data(), &size);
                this->m_pApp->AddLog((L"BS4K: エントリ " + utf8StrToWString(entry.c_str()) + L" を待っています。受信済みファイル: " + utf8StrToWString(list.c_str())).c_str(), TVTest::LOG_TYPE_INFORMATION);
            }
            return;
        }
        while (!entry.empty() && entry[0] == '/')
        {
            entry.erase(0, 1);
        }
        url = "https://arib4k.invalid/" + entry;
    }
    this->db4kRunningKey = key;
    nlohmann::json launch{
        { "profile", "bs4k" },
        { "url", url },
        { "organizationId", info.organizationId },
        { "applicationId", info.applicationId },
        { "controlCode", info.controlCode },
        { "applicationType", info.applicationType },
        { "typeName", "ARIB-HTML5" },
        { "priority", 0xff },
        { "boundaries", nlohmann::json::array() },
        { "applications", nlohmann::json::array({ {
            { "organizationId", info.organizationId },
            { "applicationId", info.applicationId },
            { "controlCode", info.controlCode },
            { "applicationType", info.applicationType },
            { "priority", 0xff },
            { "url", url },
            { "boundaries", nlohmann::json::array() },
        } }) },
        { "aitSource", nullptr },
        { "originalNetworkId", (int)this->currentChannel.NetworkID },
        { "transportStreamId", (int)this->currentChannel.TransportStreamID },
        { "serviceId", (int)this->currentService.ServiceID },
    };
    this->LaunchHtml5(launch);
}

std::string CDataBroadcastingWV2::ListDB4KFiles()
{
    if (!LoadDB4K() || !g_db4k.listFiles)
    {
        return "";
    }
    uint32_t size = 0;
    g_db4k.listFiles(nullptr, &size);
    std::string list(size, ' ');
    g_db4k.listFiles(list.data(), &size);
    list.resize(strlen(list.c_str()));
    return list;
}

bool CDataBroadcastingWV2::RespondDB4KFile(ICoreWebView2WebResourceRequestedEventArgs* args, const std::wstring& path)
{
    if (!this->webViewEnvironment)
    {
        return false;
    }
    std::vector<BYTE> data;
    std::wstring contentType;
    if (!this->GetDB4KFile(path.c_str(), data, contentType))
    {
        return false;
    }
    wil::com_ptr<IStream> stm;
    auto hGlobal = GlobalAlloc(GMEM_MOVEABLE | GMEM_NODISCARD, std::max<size_t>(data.size(), 1));
    if (!hGlobal)
    {
        return false;
    }
    memcpy(GlobalLock(hGlobal), data.data(), data.size());
    GlobalUnlock(hGlobal);
    if (FAILED(CreateStreamOnHGlobal(hGlobal, TRUE, stm.put())))
    {
        GlobalFree(hGlobal);
        return false;
    }
    ULARGE_INTEGER size;
    size.QuadPart = data.size();
    stm->SetSize(size);
    auto headers = L"Content-Type: " + contentType + L"\nCache-Control: no-store\nAccess-Control-Allow-Origin: *";
    wil::com_ptr<ICoreWebView2WebResourceResponse> response;
    if (FAILED(this->webViewEnvironment->CreateWebResourceResponse(stm.get(), 200, L"OK", headers.c_str(), response.put())))
    {
        return false;
    }
    args->put_Response(response.get());
    return true;
}

void CDataBroadcastingWV2::ProcessDB4KPending()
{
    if (this->db4kPending.empty())
    {
        return;
    }
    auto now = GetTickCount64();
    std::vector<DB4KPendingRequest> rest;
    for (auto&& req : this->db4kPending)
    {
        if (this->RespondDB4KFile(req.args.get(), req.path))
        {
            req.deferral->Complete();
        }
        else if (now >= req.deadline || !this->html5Active)
        {
            wil::com_ptr<ICoreWebView2WebResourceResponse> response;
            if (this->webViewEnvironment && SUCCEEDED(this->webViewEnvironment->CreateWebResourceResponse(nullptr, 404, L"Not Found", L"", response.put())))
            {
                req.args->put_Response(response.get());
            }
            req.deferral->Complete();
        }
        else
        {
            rest.push_back(std::move(req));
        }
    }
    this->db4kPending = std::move(rest);
}

void CDataBroadcastingWV2::ApplyHtml5Video()
{
    if (!this->html5Active || !this->html5LastVideo.is_object() || !this->webViewController)
    {
        return;
    }
    auto&& a = this->html5LastVideo;
    bool present = a.value("present", false);
    bool fullscreen = a.value("fullscreen", false);
    if (!present || fullscreen)
    {
        // 放送映像objectが無い場合と全画面指定の場合は全画面で表示
        this->invisible = true;
    }
    else
    {
        // CSSピクセル × 倍率 + WebView#2の表示位置 (レターボックス分のオフセット)
        double scale = this->html5Scale > 0 ? this->html5Scale : 1.0;
        RECT r;
        r.left = this->html5Bounds.left + (int)std::floor(a.value("cssLeft", 0.0) * scale);
        r.top = this->html5Bounds.top + (int)std::floor(a.value("cssTop", 0.0) * scale);
        r.right = this->html5Bounds.left + (int)std::ceil(a.value("cssRight", 0.0) * scale);
        r.bottom = this->html5Bounds.top + (int)std::ceil(a.value("cssBottom", 0.0) * scale);
        RECT full{};
        this->webViewController->get_Bounds(&full);
        this->videoRect = r;
        this->invisible = (r.left <= full.left + 1 && r.top <= full.top + 1 && r.right >= full.right - 1 && r.bottom >= full.bottom - 1);
    }
    this->ResizeVideoWindow();
    // enableAudioMute / display:none (STD-0013 6.1.4.1.1)
    bool mute = present && a.value("audioMute", false);
    if (mute != this->html5Muted)
    {
        this->html5Muted = mute;
        this->m_pApp->SetMute(mute);
    }
}

// ---------------------------------------------------------------
// 視聴・録画予約 / User-Agent / 外部端末連携
// ---------------------------------------------------------------

#include <chrono>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <cstring>

static long long UnixMillisNow()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

// 予約JSONの整数フィールドを読む。null保存が許容される項目
// (startTimeUnixMillis等) へvalue()を使うと例外になるため型を確認する。
static long long ReservationIntField(const nlohmann::json& r, const char* key)
{
    return r.is_object() && r.contains(key) && r[key].is_number_integer()
        ? r[key].get<long long>() : 0;
}

static std::string ReservationEdcbKey(const nlohmann::json& r);

static bool ValidReservation(const nlohmann::json& r)
{
    if (!r.is_object())
    {
        return false;
    }
    auto kind = r.value("kind", std::string());
    if (kind != "tune" && kind != "record")
    {
        return false;
    }
    for (const char* key : { "originalNetworkId", "transportStreamId", "serviceId" })
    {
        if (!r.contains(key) || !r[key].is_number_integer())
        {
            return false;
        }
        auto v = r[key].get<long long>();
        if (v < 0 || v > 0xffff)
        {
            return false;
        }
    }
    return true;
}

void CDataBroadcastingWV2::LoadReservations()
{
    std::lock_guard<std::mutex> lock(this->reservationsMutex);
    if (this->reservationsLoaded)
    {
        return;
    }
    nlohmann::json json;
    bool existed = false;
    if (!this->ReadJsonFileWithCorruptBackup(
            std::filesystem::path(this->baseDirectory) / L"reservations.json", json, existed))
    {
        // 読み込み失敗時はフラグを立てず、次回呼び出しで再試行する
        return;
    }
    nlohmann::json loaded = nlohmann::json::array();
    if (json.is_array())
    {
        for (auto&& r : json)
        {
            std::string error;
            if (ValidReservation(r) && this->ValidateReservationForStorage(r, error)
                && loaded.size() < 256)
            {
                loaded.push_back(r);
            }
        }
    }
    this->reservations = loaded;
    this->reservationsLoaded = true;
}

void CDataBroadcastingWV2::SaveReservations()
{
    nlohmann::json snapshot;
    {
        std::lock_guard<std::mutex> lock(this->reservationsMutex);
        snapshot = this->reservations;
    }
    this->WriteTextFileAtomically(
        std::filesystem::path(this->baseDirectory) / L"reservations.json", SafeJsonDump(snapshot));
}

void CDataBroadcastingWV2::ReplaceReservations(const nlohmann::json& value)
{
    this->LoadReservations();
    if (!value.is_array())
    {
        this->m_pApp->AddLog(L"予約の置換データが配列ではないため、既存の予約を保持しました。", TVTest::LOG_TYPE_WARNING);
        return;
    }
    nlohmann::json next = nlohmann::json::array();
    for (auto&& r : value)
    {
        std::string error;
        if (ValidReservation(r) && this->ValidateReservationForStorage(r, error) && next.size() < 256)
        {
            next.push_back(r);
        }
        else
        {
            this->m_pApp->AddLog((L"不正な予約を除外しました: " + utf8StrToWString(error.c_str())).c_str(),
                TVTest::LOG_TYPE_WARNING);
        }
    }
    auto conflicts = this->FindReservationConflicts(next);
    if (conflicts.is_array() && !conflicts.empty())
    {
        this->m_pApp->AddLog(L"予約に競合または実行不能な項目があります。競合する録画は開始時に警告して開始しません。",
            TVTest::LOG_TYPE_WARNING);
    }
    {
        std::lock_guard<std::mutex> lock(this->reservationsMutex);
        // ブラウザ側の正規化でEDCB渡し状態が落ちても二重登録しないよう、
        // 同じ回の既存状態を引き継ぐ。
        for (auto&& r : next)
        {
            if (r.value("kind", std::string()) != "record"
                || r.contains("edcbDispatchKey"))
            {
                continue;
            }
            for (auto&& old : this->reservations)
            {
                if (old.is_object() && old.contains("edcbDispatchKey")
                    && ReservationEdcbKey(old) == ReservationEdcbKey(r)
                    && !ReservationEdcbKey(r).empty())
                {
                    for (const char* key : { "edcbStatus", "edcbDispatchKey",
                            "edcbError", "edcbDispatchedAtUnixMillis",
                            "edcbLastAttemptUnixMillis", "edcbAttempts" })
                    {
                        if (old.contains(key))
                        {
                            r[key] = old[key];
                        }
                    }
                    break;
                }
            }
        }
        this->reservations = next;
    }
    this->SaveReservations();
    this->DispatchRecordReservationsToEdcb();
}


// ---------------------------------------------------------------
// 録画予約のEDCBへの受け渡し。
// チューナー管理と録画実行はEDCB (EpgTimerSrv) 側のバックグラウンドに
// 任せ、プラグインは予約を渡すだけにする。視聴予約は従来どおり。
// RecordingBackend=internal を明示した場合だけ従来のTVTest録画を使う。
// EDCBへ渡せなかった場合に勝手に内部録画へ切り替えることはしない
// (EdcbFallbackToInternal=1 の明示時のみ、開始時刻に内部録画で代替)。
// ---------------------------------------------------------------

bool CDataBroadcastingWV2::RecordingBackendIsEdcb()
{
    auto value = BroadcastSettings::NormalizeBroadcastSetting(
        this->GetIniItem(L"RecordingBackend", L"edcb"));
    return value != L"internal";
}

bool CDataBroadcastingWV2::EdcbFallbackToInternal()
{
    return BroadcastSettings::ParseBroadcastBool(
        this->GetIniItem(L"EdcbFallbackToInternal", L"0"), false);
}

// 渡す1回分を特定するキー (ブラウザ側 edcbDispatchKey と同じ形式)。
static std::string ReservationEdcbKey(const nlohmann::json& r)
{
    long long start = ReservationIntField(r, "startTimeUnixMillis");
    if (r.value("kind", std::string()) != "record" || start <= 0)
    {
        return std::string();
    }
    long long duration = ReservationIntField(r, "durationSeconds");
    if (duration <= 0)
    {
        duration = 3 * 60 * 60;
    }
    long long eventId = r.contains("eventId") && r["eventId"].is_number_integer()
        ? r["eventId"].get<long long>() : -1;
    return std::to_string(ReservationIntField(r, "originalNetworkId")) + ":"
        + std::to_string(ReservationIntField(r, "transportStreamId")) + ":"
        + std::to_string(ReservationIntField(r, "serviceId")) + ":"
        + (eventId >= 0 ? std::to_string(eventId) : std::string()) + ":"
        + (r.value("timed", false) ? "timed" : "") + ":"
        + std::to_string(start) + ":" + std::to_string(duration);
}

namespace {

struct EdcbClientSettings
{
    std::wstring host = L"127.0.0.1";
    int port = 4510;
    int timeoutMs = 15000;
};

bool EdcbSendAll(SOCKET sock, const uint8_t* data, size_t size)
{
    while (size > 0)
    {
        int n = send(sock, (const char*)data, (int)size, 0);
        if (n <= 0)
        {
            return false;
        }
        data += n;
        size -= (size_t)n;
    }
    return true;
}

bool EdcbRecvAll(SOCKET sock, uint8_t* data, size_t size)
{
    while (size > 0)
    {
        int n = recv(sock, (char*)data, (int)size, 0);
        if (n <= 0)
        {
            return false;
        }
        data += n;
        size -= (size_t)n;
    }
    return true;
}

// CtrlCmdの1往復 (接続ごとに新規接続)。失敗理由をerrorへ返す。
bool EdcbRoundTrip(const EdcbClientSettings& settings,
    const std::vector<uint8_t>& request, std::vector<uint8_t>& response,
    std::wstring& error)
{
    WSADATA wsa = {};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
    {
        error = L"Winsock初期化失敗";
        return false;
    }
    struct WsaCleanup { ~WsaCleanup() { WSACleanup(); } } cleanup;
    std::string host = wstrToUTF8String(settings.host.c_str());
    char port[16];
    snprintf(port, sizeof(port), "%d", settings.port);
    addrinfo hints = {};
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo* result = nullptr;
    if (getaddrinfo(host.c_str(), port, &hints, &result) != 0)
    {
        error = L"EDCB接続先を解決できません: " + settings.host;
        return false;
    }
    SOCKET sock = INVALID_SOCKET;
    for (addrinfo* ai = result; ai && sock == INVALID_SOCKET; ai = ai->ai_next)
    {
        SOCKET s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s == INVALID_SOCKET)
        {
            continue;
        }
        u_long nonBlock = 1;
        ioctlsocket(s, FIONBIO, &nonBlock);
        bool connected = connect(s, ai->ai_addr, (int)ai->ai_addrlen) == 0;
        if (!connected && WSAGetLastError() == WSAEWOULDBLOCK)
        {
            fd_set wmask;
            FD_ZERO(&wmask);
            FD_SET(s, &wmask);
            timeval tv{ settings.timeoutMs / 1000, (settings.timeoutMs % 1000) * 1000 };
            connected = select(0, nullptr, &wmask, nullptr, &tv) == 1;
        }
        if (connected)
        {
            u_long block = 0;
            ioctlsocket(s, FIONBIO, &block);
            DWORD timeout = (DWORD)settings.timeoutMs;
            setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&timeout, sizeof(timeout));
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout));
            sock = s;
        }
        else
        {
            closesocket(s);
        }
    }
    freeaddrinfo(result);
    if (sock == INVALID_SOCKET)
    {
        error = L"EDCBへ接続できません (" + settings.host + L":"
            + std::to_wstring(settings.port)
            + L")。EpgTimerSrvのネットワーク接続許可とIPを確認してください";
        return false;
    }
    struct SockClose { SOCKET s; ~SockClose() { closesocket(s); } } closer{ sock };
    if (!EdcbSendAll(sock, request.data(), request.size()))
    {
        error = L"EDCBへの送信に失敗しました";
        return false;
    }
    uint8_t head[8];
    if (!EdcbRecvAll(sock, head, sizeof(head)))
    {
        error = L"EDCBから応答がありません (タイムアウトまたは切断)";
        return false;
    }
    uint32_t param = 0, dataSize = 0;
    edcbcore::ParseResponseHeader(head, &param, &dataSize);
    if (dataSize > 64u * 1024u * 1024u)
    {
        error = L"EDCB応答が異常です";
        return false;
    }
    response.assign(dataSize, 0);
    if (dataSize > 0 && !EdcbRecvAll(sock, response.data(), dataSize))
    {
        error = L"EDCB応答の受信に失敗しました";
        return false;
    }
    if (param != edcbcore::kCmdSuccess)
    {
        error = L"EDCBが予約を受け付けませんでした (応答コード "
            + std::to_wstring(param) + L")";
        return false;
    }
    return true;
}

// Unixミリ秒をJST壁時計のSysTimeへ (EDCBの開始時刻はJST)。
edcbcore::SysTime UnixMillisToJstSysTime(long long unixMillis)
{
    long long jst = unixMillis + 9LL * 3600 * 1000;
    std::time_t seconds = (std::time_t)(jst / 1000);
    std::tm tm = {};
    gmtime_s(&tm, &seconds);
    edcbcore::SysTime t;
    t.year = (uint16_t)(tm.tm_year + 1900);
    t.month = (uint16_t)(tm.tm_mon + 1);
    t.dayOfWeek = (uint16_t)tm.tm_wday;
    t.day = (uint16_t)tm.tm_mday;
    t.hour = (uint16_t)tm.tm_hour;
    t.minute = (uint16_t)tm.tm_min;
    t.second = (uint16_t)tm.tm_sec;
    t.milliseconds = (uint16_t)(jst % 1000);
    return t;
}

} // namespace

void CDataBroadcastingWV2::DispatchRecordReservationsToEdcb()
{
    if (!this->RecordingBackendIsEdcb() || this->edcbDispatchRunning.exchange(true))
    {
        return;
    }
    // どの経路で抜けても実行中フラグを戻す。スレッドへ引き渡す
    // 時点で所有権を移し、スレッド側のRAIIが終了時に戻す。
    struct DispatchRunningGuard
    {
        std::atomic<bool>* flag;
        ~DispatchRunningGuard() { if (flag) { *flag = false; } }
    };
    DispatchRunningGuard runningGuard{ &this->edcbDispatchRunning };
    this->LoadReservations();
    auto now = UnixMillisNow();
    struct Job
    {
        std::string key;
        edcbcore::Reserve reserve;
        std::wstring title;
    };
    std::vector<Job> jobs;
    bool stateChanged = false;
    {
        std::lock_guard<std::mutex> lock(this->reservationsMutex);
        for (auto&& r : this->reservations)
        {
            if (!r.is_object() || r.value("kind", std::string()) != "record")
            {
                continue;
            }
            long long start = ReservationIntField(r, "startTimeUnixMillis");
            if (start <= 0)
            {
                // シリーズの次回未確定・開始不明は、確定してから渡す。
                continue;
            }
            long long duration = ReservationIntField(r, "durationSeconds");
            if (duration <= 0)
            {
                duration = 3 * 60 * 60;
            }
            if (start + duration * 1000 <= now)
            {
                continue;
            }
            std::string key = ReservationEdcbKey(r);
            std::string dispatchedKey = r.value("edcbDispatchKey", std::string());
            std::string status = r.value("edcbStatus", std::string());
            if (dispatchedKey == key && (status == "dispatched" || status == "stale"))
            {
                continue;
            }
            if (!dispatchedKey.empty() && dispatchedKey != key && status == "dispatched")
            {
                // 渡した後に時刻が動いた場合。二重登録を避けて自動では
                // 渡し直さず、staleとして見える形にする。シリーズの次回
                // (開始が前回より後) は新しい回として渡す。
                long long dispatchedStart = 0;
                {
                    auto pos = dispatchedKey.rfind(':');
                    auto pos2 = pos == std::string::npos
                        ? pos : dispatchedKey.rfind(':', pos - 1);
                    if (pos2 != std::string::npos)
                    {
                        try { dispatchedStart = std::stoll(dispatchedKey.substr(pos2 + 1, pos - pos2 - 1)); }
                        catch (...) {}
                    }
                }
                bool seriesNext = IsSeriesReservation(r) && dispatchedStart > 0
                    && start > dispatchedStart;
                if (!seriesNext)
                {
                    if (status != "stale")
                    {
                        r["edcbStatus"] = "stale";
                        r["edcbError"] = "開始・長さが変わりました。EDCB側は旧時刻のままです";
                        stateChanged = true;
                        this->m_pApp->AddLog(
                            L"EDCBへ渡し済みの録画予約の開始・長さが変わりました。EDCB側は旧時刻のままです。",
                            TVTest::LOG_TYPE_WARNING);
                    }
                    continue;
                }
            }
            // 失敗直後の連続再試行を避ける (開始が近い場合は短く)。
            long long lastAttempt = ReservationIntField(r, "edcbLastAttemptUnixMillis");
            long long attempts = ReservationIntField(r, "edcbAttempts");
            if (lastAttempt > 0 && status == "failed")
            {
                long long waitMs = start - now < 10 * 60 * 1000
                    ? 30 * 1000
                    : std::min<long long>(60 * 1000 * std::max<long long>(attempts, 1), 15 * 60 * 1000);
                if (now - lastAttempt < waitMs)
                {
                    continue;
                }
            }
            Job job;
            job.key = key;
            job.reserve.startTime = UnixMillisToJstSysTime(start);
            job.reserve.startTimeEpg = job.reserve.startTime;
            job.reserve.durationSecond = (uint32_t)duration;
            job.reserve.originalNetworkID = (uint16_t)ReservationIntField(r, "originalNetworkId");
            job.reserve.transportStreamID = (uint16_t)ReservationIntField(r, "transportStreamId");
            job.reserve.serviceID = (uint16_t)ReservationIntField(r, "serviceId");
            long long eventId = r.contains("eventId") && r["eventId"].is_number_integer()
                ? r["eventId"].get<long long>() : 0;
            job.reserve.eventID = eventId > 0 && eventId <= 0xffff ? (uint16_t)eventId : 0;
            auto title = r.value("title", std::string());
            if (!title.empty())
            {
                job.title = utf8StrToWString(title.c_str());
            }
            jobs.push_back(std::move(job));
            if (status.empty())
            {
                r["edcbStatus"] = "pending";
                stateChanged = true;
            }
        }
    }
    if (stateChanged)
    {
        this->SaveReservations();
    }
    if (jobs.empty())
    {
        return; // runningGuardがフラグを戻す
    }
    // 番組名・局名・概要はTVTest APIで引く (呼び出しスレッド側)。
    for (auto&& job : jobs)
    {
        if (job.reserve.eventID != 0)
        {
            TVTest::EpgEventQueryInfo query = {};
            query.NetworkID = job.reserve.originalNetworkID;
            query.TransportStreamID = job.reserve.transportStreamID;
            query.ServiceID = job.reserve.serviceID;
            query.Type = TVTest::EPG_EVENT_QUERY_EVENTID;
            query.EventID = job.reserve.eventID;
            if (auto* event = this->m_pApp->GetEpgEventInfo(&query))
            {
                RunGuarded(this->m_pApp, L"DispatchRecordReservationsToEdcb/EpgEvent", [this, &job, event]() {
                    if (job.title.empty() && event->pszEventName)
                    {
                        job.title = event->pszEventName;
                    }
                    if (event->pszEventText)
                    {
                        job.reserve.comment = event->pszEventText;
                    }
                });
                this->m_pApp->FreeEpgEventInfo(event);
            }
        }
        int numSpace = 0;
        this->m_pApp->GetTuningSpace(&numSpace);
        for (int space = 0; space < numSpace && job.reserve.stationName.empty(); space++)
        {
            for (int channel = 0; ; channel++)
            {
                TVTest::ChannelInfo channelInfo = {};
                channelInfo.Size = sizeof(channelInfo);
                if (!this->m_pApp->GetChannelInfo(space, channel, &channelInfo))
                {
                    break;
                }
                if (channelInfo.NetworkID == job.reserve.originalNetworkID
                    && channelInfo.TransportStreamID == job.reserve.transportStreamID
                    && channelInfo.ServiceID == job.reserve.serviceID)
                {
                    job.reserve.stationName = channelInfo.szChannelName;
                    break;
                }
            }
        }
        if (job.title.empty())
        {
            job.title = job.reserve.stationName.empty()
                ? L"録画予約" : job.reserve.stationName + L" 録画予約";
        }
        job.reserve.title = job.title;
    }
    EdcbClientSettings settings;
    settings.host = BroadcastSettings::TrimBroadcastSetting(
        this->GetIniItem(L"EdcbHost", L"127.0.0.1"));
    if (settings.host.empty())
    {
        settings.host = L"127.0.0.1";
    }
    settings.port = this->GetIniItem(L"EdcbPort", 4510);
    if (settings.port <= 0 || settings.port > 65535)
    {
        settings.port = 4510;
    }
    settings.timeoutMs = this->GetIniItem(L"EdcbTimeoutMs", 15000);
    settings.timeoutMs = std::clamp(settings.timeoutMs, 1000, 120000);
    if (this->edcbDispatchThread.joinable())
    {
        this->edcbDispatchThread.join();
    }
    // スレッド生成に失敗した場合はrunningGuardがフラグを戻す
    this->edcbDispatchThread = std::thread([this, settings, jobs = std::move(jobs)]() mutable {
        struct DispatchRunningGuard
        {
            std::atomic<bool>* flag;
            ~DispatchRunningGuard() { if (flag) { *flag = false; } }
        };
        DispatchRunningGuard threadGuard{ &this->edcbDispatchRunning };
        try
        {
        for (auto&& job : jobs)
        {
          RunGuarded(this->m_pApp, L"DispatchRecordReservationsToEdcb/Job", [this, &settings, &job]() {
            std::wstring error;
            std::vector<uint8_t> response;
            edcbcore::Reserve reserve;
            bool ok = EdcbRoundTrip(settings,
                    edcbcore::BuildGetDefaultReserveRequest(), response, error)
                && edcbcore::ParseReserveResponse(response.data(), response.size(), &reserve);
            if (ok)
            {
                // サーバーの既定予約 (録画フォルダ・マージン等のプリセット)
                // を土台に、番組の項目だけを入れて追加する。
                auto preset = reserve.recSetting;
                reserve = job.reserve;
                reserve.recSetting = preset;
                reserve.reserveID = 0;
                reserve.overlapMode = 0;
                reserve.reserveStatus = 0;
                reserve.recFileNameList.clear();
                response.clear();
                ok = EdcbRoundTrip(settings,
                    edcbcore::BuildAddReserveRequest(reserve), response, error);
            }
            else if (error.empty())
            {
                error = L"EDCB応答を解釈できませんでした";
            }
            auto attemptedAt = UnixMillisNow();
            {
                std::lock_guard<std::mutex> lock(this->reservationsMutex);
                for (auto&& r : this->reservations)
                {
                    if (!r.is_object() || ReservationEdcbKey(r) != job.key)
                    {
                        continue;
                    }
                    r["edcbLastAttemptUnixMillis"] = attemptedAt;
                    r["edcbAttempts"] = ReservationIntField(r, "edcbAttempts") + 1;
                    if (ok)
                    {
                        r["edcbStatus"] = "dispatched";
                        r["edcbDispatchKey"] = job.key;
                        r["edcbDispatchedAtUnixMillis"] = attemptedAt;
                        r.erase("edcbError");
                    }
                    else
                    {
                        r["edcbStatus"] = "failed";
                        r["edcbError"] = wstrToUTF8String(error.c_str());
                    }
                    break;
                }
            }
            this->SaveReservations();
            if (ok)
            {
                this->m_pApp->AddLog(
                    (L"録画予約をEDCBへ渡しました: " + job.title).c_str(),
                    TVTest::LOG_TYPE_INFORMATION);
            }
            else
            {
                this->m_pApp->AddLog(
                    (L"録画予約をEDCBへ渡せませんでした: " + job.title + L" / " + error).c_str(),
                    TVTest::LOG_TYPE_ERROR);
            }
          });
        }
        }
        catch (const std::exception& e)
        {
            LogCaughtException(this->m_pApp, L"DispatchRecordReservationsToEdcb/Thread", e);
        }
        catch (...)
        {
            LogCaughtUnknownException(this->m_pApp, L"DispatchRecordReservationsToEdcb/Thread");
        }
        // threadGuardがedcbDispatchRunningを戻す
    });
    runningGuard.flag = nullptr; // 所有権はスレッド側へ移った
}

void CDataBroadcastingWV2::CheckReservations()
{
    try
    {
    // ini ReservationCheck=0 で予約チェックを止められる (切り分け用)
    if (!this->GetIniItem(L"ReservationCheck", 1))
    {
        return;
    }
    // 前段は個別分離し、どれが失敗してもdue判定は独立に実行する。
    // プロキシ設定同期 (ini複数読み) は30秒ごと、EDCB渡し走査は
    // 15秒ごとに間引く。due判定自体は毎秒のまま。
    ULONGLONG tick = GetTickCount64();
    if (tick - this->lastProxySyncTick >= 30000)
    {
        this->lastProxySyncTick = tick;
    RunGuarded(this->m_pApp, L"CheckReservations/SyncProxySettings", [this]() {
        SyncProxySettingsFromIni(this->proxySession.get(), CaptureBaseUserAgent(this->webView.get()),
            [this](const wchar_t* key, const wchar_t* def) { return this->GetIniItem(key, def); },
            [this](const std::string& profile, const std::wstring& base) { return this->BuildUserAgent(profile, base); });
    });
    }
    RunGuarded(this->m_pApp, L"CheckReservations/LoadReservations", [this]() {
        this->LoadReservations();
    });
    // 実行判定の前に、EPG側で開始・長さが変わった既存予約を追随させる。
    // 時刻指定予約 (timed) は時刻そのものが指定なので追随対象外で、
    // 従来どおり開始時刻で実行される。
    RunGuarded(this->m_pApp, L"CheckReservations/FollowReservationChanges", [this]() {
        this->FollowReservationChanges();
    });
    // 録画予約は開始を待たず、確定した時点でEDCBへ渡す。
    // シリーズ予約も次回が確定するたびにここで渡される。
    if (tick - this->lastDispatchCheckTick >= 15000)
    {
        this->lastDispatchCheckTick = tick;
        RunGuarded(this->m_pApp, L"CheckReservations/DispatchRecordReservationsToEdcb", [this]() {
            this->DispatchRecordReservationsToEdcb();
        });
    }
    auto now = UnixMillisNow();
    std::vector<nlohmann::json> due;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(this->reservationsMutex);
        nlohmann::json kept = nlohmann::json::array();
        for (auto&& r : this->reservations)
        {
            long long start = ReservationIntField(r, "startTimeUnixMillis");
            long long expire = ReservationIntField(r, "expireTimeUnixMillis");
            if (expire > 0 && expire < now)
            {
                changed = true;
                continue;
            }
            if (start > 0 && start <= now + 2000)
            {
                changed = true;
                if (start >= now - 10 * 60 * 1000)
                {
                    due.push_back(r);
                }
                if (IsSeriesReservation(r))
                {
                    // シリーズ予約は消さず、次回放送を探す状態に戻す
                    auto next = r;
                    next["startTimeUnixMillis"] = nullptr;
                    next["eventId"] = nullptr;
                    // 次回待ちに戻す。渡し済みキーだけ残して二重登録を防ぐ。
                    next.erase("edcbStatus");
                    next.erase("edcbError");
                    kept.push_back(next);
                }
                continue;
            }
            kept.push_back(r);
        }
        this->reservations = kept;
    }
    if (changed)
    {
        this->SaveReservations();
    }
    bool edcbBackend = true; // 判定失敗時も内部録画へ勝手に切り替えない
    RunGuarded(this->m_pApp, L"CheckReservations/RecordingBackendIsEdcb", [this, &edcbBackend]() {
        edcbBackend = this->RecordingBackendIsEdcb();
    });
    for (auto&& r : due)
    {
      RunGuarded(this->m_pApp, L"CheckReservations/Due", [this, &r, edcbBackend]() {
        bool isRecord = r.value("kind", std::string()) == "record";
        if (isRecord && edcbBackend)
        {
            // 録画はEDCB側が実行する。TVTest側では選局も録画開始もしない。
            bool dispatched = r.value("edcbStatus", std::string()) == "dispatched"
                && r.value("edcbDispatchKey", std::string()) == ReservationEdcbKey(r);
            if (dispatched)
            {
                return;
            }
            if (!this->EdcbFallbackToInternal())
            {
                auto error = r.value("edcbError", std::string());
                this->m_pApp->AddLog(
                    (L"録画予約をEDCBへ渡せないまま開始時刻になりました。内部録画へは切り替えません。"
                        + (error.empty() ? std::wstring()
                            : L" / " + utf8StrToWString(error.c_str()))).c_str(),
                    TVTest::LOG_TYPE_ERROR);
                return;
            }
            this->m_pApp->AddLog(
                L"録画予約をEDCBへ渡せなかったため、ini指定により内部録画で代替します。",
                TVTest::LOG_TYPE_WARNING);
        }
        this->TuneToService(
            r.value("originalNetworkId", 0),
            r.value("transportStreamId", 0),
            r.value("serviceId", 0));
        if (isRecord)
        {
            TVTest::RecordStatusInfo status = {};
            status.Size = sizeof(status);
            bool recording = this->m_pApp->GetRecordStatus(&status)
                && status.Status != TVTest::RECORD_STATUS_NOTRECORDING;
            if (recording)
            {
                this->m_pApp->AddLog(L"録画予約の時刻になりましたが、既に録画中のため開始しませんでした。", TVTest::LOG_TYPE_WARNING);
            }
            else
            {
                TVTest::RecordInfo info = {};
                info.Size = sizeof(info);
                long long duration = ReservationIntField(r, "durationSeconds");
                if (duration <= 0)
                {
                    // 長さ不明でも無期限録画にしない (上限3時間)
                    duration = 3 * 60 * 60;
                    this->m_pApp->AddLog(L"録画予約の長さが不明なため、上限3時間で開始します。", TVTest::LOG_TYPE_WARNING);
                }
                info.StopTimeSpec = TVTest::RECORD_STOP_DURATION;
                info.StopTime.Duration = (ULONGLONG)duration * 1000;
                if (!this->m_pApp->StartRecord(&info))
                {
                    this->m_pApp->AddLog(L"録画予約の開始に失敗しました。", TVTest::LOG_TYPE_ERROR);
                }
            }
        }
      });
    }
    }
    catch (const std::exception& e)
    {
        LogCaughtException(this->m_pApp, L"CheckReservations", e);
    }
    catch (...)
    {
        LogCaughtUnknownException(this->m_pApp, L"CheckReservations");
    }
}

// CaptionAudioMode (主/副音声) の適用。
// iniに明示された場合だけ、番組ごとに一度、現在番組のEPG音声構成
// (主音声フラグ・デュアルモノラル) から選択先を決めて
// MESSAGE_SELECTAUDIO相当 (SelectAudio) で切り替える。
// 明示が無い既定 (main) では従来どおりユーザーの音声選択に触れない。
// 字幕言語 (CaptionLanguage) は字幕ストリーム自体を選ぶAPIが
// TVTestプラグインAPIに無いため、設定保持とconfig公開までとし、
// 実際の字幕選択はブラウザ側の字幕描画に委ねる。
void CDataBroadcastingWV2::ApplyCaptionAudioMode()
{
    // 番組単位で一度だけの処理なので5秒に1回で十分 (ini読みも間引く)
    ULONGLONG tick = GetTickCount64();
    if (tick - this->lastCaptionAudioTick < 5000)
    {
        return;
    }
    this->lastCaptionAudioTick = tick;
    auto configured = BroadcastSettings::TrimBroadcastSetting(this->GetIniItem(L"CaptionAudioMode", L""));
    if (configured.empty() || !this->currentService.ServiceID)
    {
        return;
    }
    auto mode = BroadcastSettings::NormalizeCaptionAudioMode(configured);
    // 番組 (サービス+イベント) ごとに一度だけ適用し、手動の音声切替と
    // 毎秒取り合わないようにする。
    TVTest::ProgramInfo program = {};
    program.Size = sizeof(program);
    int eventId = this->m_pApp->GetCurrentProgramInfo(&program, false) ? (int)program.EventID : -1;
    auto key = std::to_string((int)this->currentChannel.NetworkID) + "/"
        + std::to_string((int)this->currentService.ServiceID) + "/"
        + std::to_string(eventId) + "/" + wstrToUTF8String(mode.c_str());
    if (key == this->captionAudioAppliedKey)
    {
        return;
    }

    bool applied = false;
    bool definitive = false;
    if (auto* event = this->m_pApp->GetCurrentEpgEventInfo(0, false))
    {
      RunGuarded(this->m_pApp, L"ApplyCaptionAudioMode/EpgEvent", [this, event, &applied, &definitive, &mode]() {
        definitive = true;
        const TVTest::EpgEventAudioInfo* mainAudio = nullptr;
        const TVTest::EpgEventAudioInfo* subAudio = nullptr;
        const TVTest::EpgEventAudioInfo* dualMono = nullptr;
        for (int i = 0; i < event->AudioListLength && event->AudioList; i++)
        {
            auto* audio = event->AudioList[i];
            if (!audio)
            {
                continue;
            }
            if (audio->ComponentType == 2)
            {
                if (!dualMono)
                {
                    dualMono = audio;
                }
            }
            if (audio->Flags & TVTest::EPG_EVENT_AUDIO_FLAG_MAINCOMPONENT)
            {
                if (!mainAudio)
                {
                    mainAudio = audio;
                }
            }
            else if (!subAudio)
            {
                subAudio = audio;
            }
        }
        auto select = [this, &applied](const TVTest::EpgEventAudioInfo* audio,
            TVTest::DualMonoChannel channel) {
            if (!audio)
            {
                return;
            }
            Audio selection;
            selection.componentId = audio->ComponentTag;
            if (channel != TVTest::DUAL_MONO_CHANNEL_INVALID)
            {
                selection.dualMonoChannel = channel;
            }
            this->SelectAudio(selection);
            applied = true;
        };
        if (mode == L"sub")
        {
            if (subAudio && subAudio != dualMono)
            {
                select(subAudio, TVTest::DUAL_MONO_CHANNEL_INVALID);
            }
            else
            {
                select(dualMono, TVTest::DUAL_MONO_CHANNEL_SUB);
            }
        }
        else if (mode == L"main-sub")
        {
            if (dualMono)
            {
                select(dualMono, TVTest::DUAL_MONO_CHANNEL_BOTH);
            }
            else
            {
                select(mainAudio, TVTest::DUAL_MONO_CHANNEL_INVALID);
            }
        }
        else
        {
            if (dualMono && (!mainAudio || mainAudio == dualMono))
            {
                select(dualMono, TVTest::DUAL_MONO_CHANNEL_MAIN);
            }
            else
            {
                select(mainAudio, TVTest::DUAL_MONO_CHANNEL_INVALID);
            }
        }
      });
        this->m_pApp->FreeEpgEventInfo(event);
    }
    if (!applied)
    {
        // EPG音声構成が取れない場合はインデックスで近似する。
        // 主+副はインデックスでは表現できないため触らない。
        int count = this->m_pApp->GetAudioStreamCount();
        if (mode == L"sub" && count > 1)
        {
            applied = this->m_pApp->SetAudioStream(1);
        }
        else if (mode == L"main" && count > 0)
        {
            applied = this->m_pApp->SetAudioStream(0);
        }
    }
    if (applied || definitive)
    {
        // 番組ごとに一度だけ。EPGが取れず未適用の間は再試行する。
        this->captionAudioAppliedKey = key;
    }
    if (applied)
    {
        // 適用した音声を「主音声」として扱い、BML側の一時切替から
        // 戻る先もこの選択にする。
        this->isPlayingMainAudio = true;
        this->UpdateAudioStream();
    }
}

// User-Agentの先頭に置く製品トークン用に空白をハイフンへ寄せる
static std::wstring UserAgentProductToken(std::wstring value)
{
    for (auto&& c : value)
    {
        if (c == L' ' || c == L'\t')
        {
            c = L'-';
        }
    }
    return value.empty() ? std::wstring(L"TVTest") : value;
}

std::wstring CDataBroadcastingWV2::BuildUserAgent(const std::string& profile, const std::wstring& baseUserAgent)
{
    // makeridは6桁16進表記 (既定000000。旧既定の00等もゼロ埋めして整える)
    auto maker = NormalizeMakerId(this->GetIniItem(L"Html5MakerId", L"000000"));
    auto model = NormalizeVersionPart(this->GetIniItem(L"Html5ModelName", L"TVTest"), L"TVTest");
    auto browserVersion = NormalizeVersionPart(this->GetIniItem(L"Html5BrowserVersion", L"1.0"), L"1.0");
    // サービス版数 (Hybridcast/1.0等の/以降) はブラウザ版数とは分離する。
    // Html5ServiceVersion未設定時は従来互換: standardのHybridcastのみ
    // ブラウザ版数を流用し、それ以外は1.0固定だった従来の値を保つ
    auto serviceVersionSetting = SanitizeUserAgentPart(this->GetIniItem(L"Html5ServiceVersion", L""));
    // Html5UserAgentFormat: standard (既定) / detailed / token / legacy
    // 未知の値はstandardとして扱う。Html5UserAgent等で全体を上書きした場合はそちらが優先される
    auto format = BroadcastSettings::NormalizeBroadcastSetting(this->GetIniItem(L"Html5UserAgentFormat", L"standard"));
    auto normalizedProfile = NormalizeProfile(profile);
    bool bs4k = normalizedProfile == "bs4k";
    bool bml = normalizedProfile == "bml";
    bool epg = normalizedProfile == "epg";
    if (epg)
    {
        // EPG専用User-Agent。ini EpgUserAgentの上書きが最優先。
        // 上書きが無ければEPG/1.0トークン形式で組み立てる。
        // プラグイン自身にEPG用途のHTTP取得経路は現状無いため、この値は
        // config/statusで公開するに留まる。TVTest本体のEPG取得に使われる
        // User-Agentはプラグインからは制御できない。
        auto overrideUserAgent = NormalizeUserAgentOverride(this->GetIniItem(L"EpgUserAgent", L""));
        if (!overrideUserAgent.empty())
        {
            return overrideUserAgent;
        }
        std::wstring result = baseUserAgent;
        if (!result.empty())
        {
            result += L" ";
        }
        result += L"EPG/1.0 (" + maker + L";" + model + L";TVTDataBroadcastingHybrid;" + browserVersion + L";)";
        return result;
    }
    std::wstring serviceName = bs4k ? L"A-PAB" : bml ? L"BML" : epg ? L"EPG" : L"Hybridcast";
    std::wstring resolution = bs4k ? L"4K,4K" : L"HD,4K";
    auto serviceVersion = [&serviceVersionSetting, &browserVersion, &format, bs4k, bml, epg]() {
        if (!serviceVersionSetting.empty())
        {
            return serviceVersionSetting;
        }
        if (format != L"detailed" && format != L"token" && format != L"legacy" && !bs4k && !bml && !epg)
        {
            return browserVersion;
        }
        return std::wstring(L"1.0");
    }();
    if (format == L"detailed")
    {
        // 放送サービス情報と受信機情報を括弧内にまとめた詳細形式
        return L"Mozilla/5.0 (Linux; " + serviceName + L"/" + serviceVersion + L" (" + resolution + L";" + maker + L";" + model + L";" + browserVersion + L";0001;); "
            + L"DataBroadcastBrowser/" + browserVersion + L" (" + maker + L";" + model + L";0001;0001); CC/JPN) "
            + L"TVTDataBroadcastingHybrid/" + browserVersion;
    }
    if (format == L"token")
    {
        // 製品トークンを先頭に置く形式。末尾の版数フィールドは
        // 他形式と揃えた4桁ゼロ埋め表記にする
        return UserAgentProductToken(model) + L" " + serviceName + L"/" + serviceVersion + L" (" + resolution + L";" + maker + L";" + model + L";0001;0001;) "
            + L"TVTDataBroadcastingHybrid/" + browserVersion;
    }
    if (format == L"legacy")
    {
        // 製品トークンの後ろに通常のブラウザUser-Agentを続ける旧形式
        std::wstring browser = baseUserAgent.empty()
            ? std::wstring(L"Mozilla/5.0 (Linux) AppleWebKit/537.36 (KHTML, like Gecko)")
            : baseUserAgent;
        return UserAgentProductToken(model) + L" " + serviceName + L"/" + serviceVersion + L" (" + resolution + L";" + maker + L";" + model + L";0001;0001;) "
            + browser + L" TVTDataBroadcastingHybrid/" + browserVersion;
    }
    // standard: ブラウザ既定のUser-Agentの末尾に放送サービス情報を追加する従来形式
    std::wstring result = baseUserAgent;
    if (!result.empty())
    {
        result += L" ";
    }
    if (bs4k)
    {
        // 解像度フィールドは3840x2160ではなく4K,4K型で表す
        result += L"A-PAB/" + serviceVersion + L" (4K,4K;" + maker + L";" + model + L";" + browserVersion + L";)";
    }
    else
    {
        result += serviceName + L"/" + serviceVersion + L" (" + maker + L";" + model + L";TVTDataBroadcastingHybrid;" + browserVersion + L";)";
    }
    return result;
}

static bool SendAll(SOCKET socket, const char* data, size_t size)
{
    while (size > 0)
    {
        int sent = send(socket, data, (int)std::min<size_t>(size, 65536), 0);
        if (sent <= 0)
        {
            return false;
        }
        data += sent;
        size -= (size_t)sent;
    }
    return true;
}

static bool SendAll(SOCKET socket, const std::string& data)
{
    return SendAll(socket, data.data(), data.size());
}

static std::string LowerAscii(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    return s;
}

static std::string TrimAscii(const std::string& s)
{
    auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
    {
        return {};
    }
    auto last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

static std::map<std::string, std::string> ParseHttpHeaders(const std::string& head)
{
    std::map<std::string, std::string> headers;
    std::istringstream stream(head);
    std::string line;
    std::getline(stream, line);
    while (std::getline(stream, line))
    {
        auto pos = line.find(':');
        if (pos != std::string::npos)
        {
            headers[LowerAscii(TrimAscii(line.substr(0, pos)))] = TrimAscii(line.substr(pos + 1));
        }
    }
    return headers;
}

// WebSocketのハンドシェイクに使うSHA-1とBase64
static std::string Sha1(const std::string& input)
{
    uint32_t h[5] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 };
    std::string data = input;
    uint64_t bits = (uint64_t)input.size() * 8;
    data.push_back((char)0x80);
    while ((data.size() % 64) != 56)
    {
        data.push_back(0);
    }
    for (int i = 7; i >= 0; i--)
    {
        data.push_back((char)((bits >> (i * 8)) & 0xff));
    }
    auto rol = [](uint32_t v, int n) { return (v << n) | (v >> (32 - n)); };
    for (size_t offset = 0; offset < data.size(); offset += 64)
    {
        uint32_t w[80] = {};
        for (int i = 0; i < 16; i++)
        {
            w[i] = ((uint32_t)(unsigned char)data[offset + i * 4] << 24)
                | ((uint32_t)(unsigned char)data[offset + i * 4 + 1] << 16)
                | ((uint32_t)(unsigned char)data[offset + i * 4 + 2] << 8)
                | (uint32_t)(unsigned char)data[offset + i * 4 + 3];
        }
        for (int i = 16; i < 80; i++)
        {
            w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++)
        {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | ((~b) & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6; }
            uint32_t temp = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = temp;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    std::string result;
    for (int i = 0; i < 5; i++)
    {
        for (int j = 3; j >= 0; j--)
        {
            result.push_back((char)((h[i] >> (j * 8)) & 0xff));
        }
    }
    return result;
}

static std::string Base64Encode(const std::string& input)
{
    static const char* table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string result;
    for (size_t i = 0; i < input.size(); i += 3)
    {
        uint32_t v = (uint32_t)(unsigned char)input[i] << 16;
        int remain = (int)std::min<size_t>(3, input.size() - i);
        if (remain > 1) v |= (uint32_t)(unsigned char)input[i + 1] << 8;
        if (remain > 2) v |= (uint32_t)(unsigned char)input[i + 2];
        result.push_back(table[(v >> 18) & 63]);
        result.push_back(table[(v >> 12) & 63]);
        result.push_back(remain > 1 ? table[(v >> 6) & 63] : '=');
        result.push_back(remain > 2 ? table[v & 63] : '=');
    }
    return result;
}

static bool SendWebSocketFrame(SOCKET socket, unsigned char opcode, const std::string& payload)
{
    std::string frame;
    frame.push_back((char)(0x80 | opcode));
    if (payload.size() < 126)
    {
        frame.push_back((char)payload.size());
    }
    else if (payload.size() <= 0xffff)
    {
        frame.push_back((char)126);
        frame.push_back((char)((payload.size() >> 8) & 0xff));
        frame.push_back((char)(payload.size() & 0xff));
    }
    else
    {
        frame.push_back((char)127);
        for (int i = 7; i >= 0; i--)
        {
            frame.push_back((char)(((uint64_t)payload.size() >> (i * 8)) & 0xff));
        }
    }
    frame += payload;
    return SendAll(socket, frame);
}

nlohmann::json CDataBroadcastingWV2::CompanionStatus()
{
    this->LoadReservations();
    size_t reservationCount = 0;
    {
        std::lock_guard<std::mutex> lock(this->reservationsMutex);
        reservationCount = this->reservations.size();
    }
    nlohmann::json status = {
        { "type", "status" },
        { "html5Active", this->html5Active },
        { "originalNetworkId", (int)this->currentChannel.NetworkID },
        { "transportStreamId", (int)this->currentChannel.TransportStreamID },
        { "serviceId", (int)this->currentService.ServiceID },
        { "reservations", reservationCount },
        { "drcsCacheReady", std::filesystem::exists(
            std::filesystem::path(this->baseDirectory) / L"drcs-cache") },
    };
    for (auto&& [key, value] : this->ReceiverSettingsJson().items())
    {
        status[key] = value;
    }
    return status;
}

// ---------------------------------------------------------------
// 受信機まわりの表示・連携
// 番組情報・信号状態のスナップショット、視聴履歴、番組検索、
// チャンネルバナー、番組表からの案内表示を扱う。
// TVTest APIの呼び出しはUIスレッド側で行い、外部端末連携の
// スレッドからはキャッシュ済みJSONだけを読む。
// ---------------------------------------------------------------
namespace {
struct GenreEntry { const char* name; const char* color; };
const GenreEntry kGenreTable[16] = {
    { "ニュース／報道", "#4a7ebb" }, { "スポーツ", "#3d9970" },
    { "情報／ワイドショー", "#e0a458" }, { "ドラマ", "#b565a7" },
    { "音楽", "#7d6fb8" }, { "バラエティ", "#d97742" },
    { "映画", "#8c6d4f" }, { "アニメ／特撮", "#4fa3a5" },
    { "ドキュメンタリー／教養", "#6b8e5a" }, { "劇場／公演", "#a5526e" },
    { "趣味／教育", "#5a7d9a" }, { "福祉", "#7a9e7e" },
    { "予備", "#888888" }, { "予備", "#888888" },
    { "拡張", "#888888" }, { "その他", "#666666" },
};

// EPG日時はUTC+9表記。Unixミリ秒(UTC)へ変換する。
long long EpgTimeToUnixMillis(const SYSTEMTIME& st)
{
    FILETIME ft = {};
    if (!SystemTimeToFileTime(&st, &ft))
    {
        return 0;
    }
    ULARGE_INTEGER value;
    value.LowPart = ft.dwLowDateTime;
    value.HighPart = ft.dwHighDateTime;
    return (long long)(value.QuadPart / 10000ULL) - 11644473600000LL - 9LL * 3600 * 1000;
}

std::string FormatClockJst(long long unixMillis)
{
    long long jst = unixMillis + 9LL * 3600 * 1000;
    long long dayMs = ((jst % 86400000LL) + 86400000LL) % 86400000LL;
    char buf[16];
    snprintf(buf, sizeof(buf), "%02lld:%02lld", dayMs / 3600000LL, (dayMs / 60000LL) % 60LL);
    return buf;
}

std::string PercentEncode(const std::string& value)
{
    static const char* hex = "0123456789ABCDEF";
    std::string result;
    for (unsigned char c : value)
    {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')
            || c == '-' || c == '_' || c == '.' || c == '~')
        {
            result += (char)c;
        }
        else
        {
            result += '%';
            result += hex[c >> 4];
            result += hex[c & 0x0f];
        }
    }
    return result;
}

// 検索用の簡易正規化: ASCII小文字化とカタカナ→ひらがな。
std::string FoldSearchText(const std::string& value)
{
    std::string result;
    for (size_t i = 0; i < value.size();)
    {
        unsigned char c = (unsigned char)value[i];
        if (c < 0x80)
        {
            result += (char)std::tolower(c);
            i++;
            continue;
        }
        // UTF-8のコードポイントを1つ読む
        uint32_t cp = 0;
        size_t len = 0;
        if ((c & 0xe0) == 0xc0 && i + 1 < value.size()) { cp = c & 0x1f; len = 2; }
        else if ((c & 0xf0) == 0xe0 && i + 2 < value.size()) { cp = c & 0x0f; len = 3; }
        else if ((c & 0xf8) == 0xf0 && i + 3 < value.size()) { cp = c & 0x07; len = 4; }
        if (len == 0)
        {
            result += value[i];
            i++;
            continue;
        }
        for (size_t j = 1; j < len; j++)
        {
            cp = (cp << 6) | ((unsigned char)value[i + j] & 0x3f);
        }
        if (cp >= 0x30a1 && cp <= 0x30f6)
        {
            cp -= 0x60;
        }
        // 再エンコード
        if (cp < 0x80) { result += (char)cp; }
        else if (cp < 0x800)
        {
            result += (char)(0xc0 | (cp >> 6));
            result += (char)(0x80 | (cp & 0x3f));
        }
        else if (cp < 0x10000)
        {
            result += (char)(0xe0 | (cp >> 12));
            result += (char)(0x80 | ((cp >> 6) & 0x3f));
            result += (char)(0x80 | (cp & 0x3f));
        }
        else
        {
            result += (char)(0xf0 | (cp >> 18));
            result += (char)(0x80 | ((cp >> 12) & 0x3f));
            result += (char)(0x80 | ((cp >> 6) & 0x3f));
            result += (char)(0x80 | (cp & 0x3f));
        }
        i += len;
    }
    return result;
}

// EPG詳細の付加情報 (拡張テキスト・音声・映像・関連番組等) をJSONへ足す。
void AddEpgDetail(nlohmann::json& program, const TVTest::EpgEventInfo* event)
{
    if (!event)
    {
        return;
    }
    if (event->pszEventExtendedText)
    {
        program["extendedText"] = wstrToUTF8String(event->pszEventExtendedText);
    }
    program["freeCaMode"] = (int)event->FreeCaMode;
    program["runningStatus"] = (int)event->RunningStatus;
    program["videoCount"] = (int)event->VideoListLength;
    program["eventGroupCount"] = (int)event->EventGroupListLength;
    nlohmann::json audio = nlohmann::json::array();
    for (int i = 0; i < event->AudioListLength && event->AudioList; i++)
    {
        auto* a = event->AudioList[i];
        if (!a)
        {
            continue;
        }
        nlohmann::json item = {
            { "componentType", (int)a->ComponentType },
            { "flags", (int)a->Flags },
        };
        if (a->pszText)
        {
            item["text"] = wstrToUTF8String(a->pszText);
        }
        audio.push_back(item);
    }
    program["audio"] = audio;
    nlohmann::json groups = nlohmann::json::array();
    for (int i = 0; i < event->EventGroupListLength && event->EventGroupList; i++)
    {
        auto* g = event->EventGroupList[i];
        if (!g)
        {
            continue;
        }
        nlohmann::json events = nlohmann::json::array();
        for (int j = 0; j < g->EventListLength && g->EventList; j++)
        {
            auto& e = g->EventList[j];
            events.push_back({
                { "originalNetworkId", (int)e.NetworkID },
                { "transportStreamId", (int)e.TransportStreamID },
                { "serviceId", (int)e.ServiceID },
                { "eventId", (int)e.EventID },
            });
        }
        groups.push_back({ { "groupType", (int)g->GroupType }, { "events", events } });
    }
    program["eventGroups"] = groups;
}

// 局ロゴ (本体保持分) をBMPのbase64 data URLにする。無ければ空。
std::string LogoDataUrl(TVTest::CTVTestApp* app, WORD networkId, WORD serviceId)
{
    UINT available = app->GetAvailableLogoType(networkId, serviceId);
    if (available == 0)
    {
        return std::string();
    }
    int type = 5;
    while (type > 0 && !(available & (1u << type)))
    {
        type--;
    }
    HBITMAP bitmap = app->GetLogo(networkId, serviceId, (BYTE)type);
    if (!bitmap)
    {
        return std::string();
    }
    std::string result;
    BITMAP bm = {};
    if (GetObjectW(bitmap, sizeof(bm), &bm) && bm.bmWidth > 0 && bm.bmHeight > 0
        && bm.bmBitsPixel >= 24)
    {
        int width = bm.bmWidth;
        int height = bm.bmHeight;
        int rowBytes = ((width * 3 + 3) / 4) * 4;
        std::vector<BYTE> pixels((size_t)rowBytes * height, 0);
        BITMAPINFOHEADER header = {};
        header.biSize = sizeof(header);
        header.biWidth = width;
        header.biHeight = -height;
        header.biPlanes = 1;
        header.biBitCount = 24;
        header.biCompression = BI_RGB;
        HDC dc = GetDC(nullptr);
        int lines = dc ? GetDIBits(dc, bitmap, 0, height, pixels.data(),
            (BITMAPINFO*)&header, DIB_RGB_COLORS) : 0;
        if (dc)
        {
            ReleaseDC(nullptr, dc);
        }
        if (lines == height)
        {
            std::vector<BYTE> file;
            auto put16 = [&file](uint16_t v) {
                file.push_back((BYTE)(v & 0xff));
                file.push_back((BYTE)(v >> 8));
            };
            auto put32 = [&file](uint32_t v) {
                file.push_back((BYTE)(v & 0xff));
                file.push_back((BYTE)((v >> 8) & 0xff));
                file.push_back((BYTE)((v >> 16) & 0xff));
                file.push_back((BYTE)((v >> 24) & 0xff));
            };
            uint32_t dataSize = (uint32_t)pixels.size();
            file.push_back('B');
            file.push_back('M');
            put32(14 + 40 + dataSize);
            put16(0);
            put16(0);
            put32(14 + 40);
            put32(40);
            put32((uint32_t)width);
            put32((uint32_t)height);
            put16(1);
            put16(24);
            put32(0);
            put32(dataSize);
            put32(0);
            put32(0);
            put32(0);
            put32(0);
            // BMPは下から上の行順
            for (int y = height - 1; y >= 0; y--)
            {
                file.insert(file.end(), pixels.begin() + (size_t)y * rowBytes,
                    pixels.begin() + (size_t)(y + 1) * rowBytes);
            }
            static const char* b64 =
                "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            std::string encoded;
            for (size_t i = 0; i < file.size(); i += 3)
            {
                uint32_t v = (uint32_t)file[i] << 16;
                int remain = (int)std::min<size_t>(3, file.size() - i);
                if (remain > 1) { v |= (uint32_t)file[i + 1] << 8; }
                if (remain > 2) { v |= file[i + 2]; }
                encoded += b64[(v >> 18) & 63];
                encoded += b64[(v >> 12) & 63];
                encoded += remain > 1 ? b64[(v >> 6) & 63] : '=';
                encoded += remain > 2 ? b64[v & 63] : '=';
            }
            result = "data:image/bmp;base64," + encoded;
        }
    }
    DeleteObject(bitmap);
    return result;
}
} // namespace

void CDataBroadcastingWV2::RefreshReceiverSnapshot(bool forceEpgCache)
{
    try
    {
    ULONGLONG tick = GetTickCount64();
    if (!forceEpgCache && tick - this->lastSnapshotTick < 5000)
    {
        return;
    }
    // ini ReceiverSnapshot=0 で受信機スナップショット更新を止められる (切り分け用)
    if (!this->GetIniItem(L"ReceiverSnapshot", 1))
    {
        // 無効時も5秒間隔でしかiniを見ない
        this->lastSnapshotTick = tick;
        return;
    }
    // lastSnapshotTickは更新成功後に立てる (失敗時は次回再試行)

    nlohmann::json snapshot = nlohmann::json::object();
    snapshot["serviceName"] = wstrArrayToUTF8String(this->currentService.szServiceName);
    snapshot["channelName"] = wstrArrayToUTF8String(this->currentChannel.szChannelName);
    snapshot["originalNetworkId"] = (int)this->currentChannel.NetworkID;
    snapshot["transportStreamId"] = (int)this->currentChannel.TransportStreamID;
    snapshot["serviceId"] = (int)this->currentService.ServiceID;
    snapshot["updatedAtUnixMillis"] = UnixMillisNow();
    snapshot["subtitleAvailable"] = this->currentService.SubtitlePID != 0;
    snapshot["audioStreamCount"] = (int)this->currentService.NumAudioPIDs;
    snapshot["logoAvailableTypes"] =
        (int)this->m_pApp->GetAvailableLogoType(
            this->currentChannel.NetworkID, this->currentService.ServiceID);
    {
        TVTest::VideoInfo video = {};
        video.Size = sizeof(video);
        if (this->m_pApp->GetVideoInfo(&video) && video.Width > 0)
        {
            snapshot["video"] = {
                { "width", video.Width },
                { "height", video.Height },
                { "xAspect", video.XAspect },
                { "yAspect", video.YAspect },
            };
        }
        TVTest::AudioInfo audioInfo = {};
        audioInfo.Size = sizeof(audioInfo);
        if (this->m_pApp->GetAudioInfo(&audioInfo))
        {
            snapshot["audioInfo"] = {
                { "frequency", (long long)audioInfo.Frequency },
                { "originalChannelCount", (int)audioInfo.OriginalChannelCount },
                { "outputChannelCount", (int)audioInfo.OutputChannelCount },
                { "dualMono", (audioInfo.Status & TVTest::AUDIO_INFO_STATUS_DUAL_MONO) != 0 },
            };
        }
        TVTest::RecordStatusInfo record = {};
        record.Size = sizeof(record);
        if (this->m_pApp->GetRecordStatus(&record))
        {
            snapshot["recordStatus"] = {
                { "status", (long long)record.Status },
                { "recordTimeMs", (long long)record.RecordTime },
                { "pauseTimeMs", (long long)record.PauseTime },
            };
        }
        TVTest::EpgCaptureStatusInfo capture = {};
        capture.Size = sizeof(capture);
        capture.NetworkID = this->currentChannel.NetworkID;
        capture.TransportStreamID = this->currentChannel.TransportStreamID;
        capture.ServiceID = this->currentService.ServiceID;
        capture.Status = TVTest::EPG_CAPTURE_STATUS_SCHEDULEBASICCOMPLETED
            | TVTest::EPG_CAPTURE_STATUS_SCHEDULEEXTENDEDCOMPLETED
            | TVTest::EPG_CAPTURE_STATUS_HASSCHEDULEBASIC
            | TVTest::EPG_CAPTURE_STATUS_HASSCHEDULEEXTENDED;
        if (this->m_pApp->GetEpgCaptureStatus(&capture))
        {
            snapshot["epgCapture"] = {
                { "basicCompleted",
                  (capture.Status & TVTest::EPG_CAPTURE_STATUS_SCHEDULEBASICCOMPLETED) != 0 },
                { "extendedCompleted",
                  (capture.Status & TVTest::EPG_CAPTURE_STATUS_SCHEDULEEXTENDEDCOMPLETED) != 0 },
                { "hasBasic",
                  (capture.Status & TVTest::EPG_CAPTURE_STATUS_HASSCHEDULEBASIC) != 0 },
                { "hasExtended",
                  (capture.Status & TVTest::EPG_CAPTURE_STATUS_HASSCHEDULEEXTENDED) != 0 },
            };
        }
    }

    // 信号状態
    {
        TVTest::StatusInfo status = {};
        status.Size = sizeof(status);
        if (this->m_pApp->GetStatus(&status))
        {
            double db = status.SignalLevel;
            long long errors = (long long)status.ErrorPacketCount + status.DropPacketCount;
            int score = db >= 15.0 ? 2 : db >= 8.0 ? 1 : 0;
            if (errors > 1000 && score > 0)
            {
                score--;
            }
            snapshot["signal"] = {
                { "signalLevelDb", db },
                { "bitRate", (long long)status.BitRate },
                { "errorPackets", (long long)status.ErrorPacketCount },
                { "dropPackets", (long long)status.DropPacketCount },
                { "level", score >= 2 ? "good" : score == 1 ? "fair" : "poor" },
                { "label", score >= 2 ? "良好" : score == 1 ? "普通" : "弱い" },
            };
        }
    }

    // 現在／次の番組
    auto programJson = [this](bool next) -> nlohmann::json {
        WCHAR name[512] = {};
        WCHAR text[2048] = {};
        TVTest::ProgramInfo info = {};
        info.Size = sizeof(info);
        info.pszEventName = name;
        info.MaxEventName = _countof(name);
        info.pszEventText = text;
        info.MaxEventText = _countof(text);
        if (!this->m_pApp->GetCurrentProgramInfo(&info, next))
        {
            return nullptr;
        }
        long long startMs = EpgTimeToUnixMillis(info.StartTime);
        nlohmann::json program = {
            { "title", wstrToUTF8String(name) },
            { "text", wstrToUTF8String(text) },
            { "eventId", (int)info.EventID },
            { "startTimeUnixMillis", startMs },
            { "durationSeconds", (long long)info.Duration },
            { "timeRange", FormatClockJst(startMs) + "–" + FormatClockJst(startMs + (long long)info.Duration * 1000) },
        };
        // ジャンルはEPG詳細から取る
        TVTest::EpgEventQueryInfo query = {};
        query.NetworkID = this->currentChannel.NetworkID;
        query.TransportStreamID = this->currentChannel.TransportStreamID;
        query.ServiceID = this->currentService.ServiceID;
        query.Type = TVTest::EPG_EVENT_QUERY_EVENTID;
        query.EventID = info.EventID;
        if (auto* event = this->m_pApp->GetEpgEventInfo(&query))
        {
            RunGuarded(this->m_pApp, L"RefreshReceiverSnapshot/EpgEvent", [this, &program, event]() {
                if (event->ContentListLength > 0 && event->ContentList)
                {
                    int genre = event->ContentList[0].ContentNibbleLevel1;
                    program["genreLevel1"] = genre;
                    program["genreName"] = kGenreTable[genre & 0x0f].name;
                    program["genreColor"] = kGenreTable[genre & 0x0f].color;
                }
                AddEpgDetail(program, event);
                program["subtitleAvailable"] = this->currentService.SubtitlePID != 0;
            });
            this->m_pApp->FreeEpgEventInfo(event);
        }
        return program;
    };
    snapshot["currentProgram"] = programJson(false);
    snapshot["nextProgram"] = programJson(true);

    {
        std::lock_guard<std::mutex> lock(this->receiverSnapshotMutex);
        this->receiverSnapshot = snapshot;
    }
    this->lastSnapshotTick = tick;

    // 番組検索用に現在サービスのEPGをキャッシュする (60秒ごと／選局時)
    if (forceEpgCache || tick - this->lastEpgCacheTick >= 60000
        || this->lastEpgCacheServiceId != (int)this->currentService.ServiceID)
    {
        TVTest::EpgEventList list = {};
        list.NetworkID = this->currentChannel.NetworkID;
        list.TransportStreamID = this->currentChannel.TransportStreamID;
        list.ServiceID = this->currentService.ServiceID;
        nlohmann::json cache = nlohmann::json::array();
        if (this->m_pApp->GetEpgEventList(&list))
        {
          RunGuarded(this->m_pApp, L"RefreshReceiverSnapshot/EpgEventList", [this, &list, &cache, &snapshot]() {
            for (int i = 0; i < list.NumEvents && cache.size() < 2000; i++)
            {
                auto* event = list.EventList ? list.EventList[i] : nullptr;
                if (!event)
                {
                    continue;
                }
                long long startMs = EpgTimeToUnixMillis(event->StartTime);
                nlohmann::json item = {
                    { "title", event->pszEventName ? wstrToUTF8String(event->pszEventName) : "" },
                    { "text", event->pszEventText ? wstrToUTF8String(event->pszEventText) : "" },
                    { "eventId", (int)event->EventID },
                    { "startTimeUnixMillis", startMs },
                    { "durationSeconds", (long long)event->Duration },
                    { "timeRange", FormatClockJst(startMs) + "–" + FormatClockJst(startMs + (long long)event->Duration * 1000) },
                    { "serviceName", snapshot["serviceName"] },
                };
                if (event->ContentListLength > 0 && event->ContentList)
                {
                    int genre = event->ContentList[0].ContentNibbleLevel1;
                    item["genreLevel1"] = genre;
                    item["genreName"] = kGenreTable[genre & 0x0f].name;
                    item["genreColor"] = kGenreTable[genre & 0x0f].color;
                }
                AddEpgDetail(item, event);
                cache.push_back(item);
            }
          });
            this->m_pApp->FreeEpgEventList(&list);
            std::lock_guard<std::mutex> lock(this->receiverSnapshotMutex);
            this->epgCache = cache;
            this->lastEpgCacheTick = tick;
            this->lastEpgCacheServiceId = (int)this->currentService.ServiceID;
        }
    }
    }
    catch (const std::exception& e)
    {
        LogCaughtException(this->m_pApp, L"RefreshReceiverSnapshot", e);
    }
    catch (...)
    {
        LogCaughtUnknownException(this->m_pApp, L"RefreshReceiverSnapshot");
    }
}

// 予約の自動延長・時間変更追随。
// eventIdとサービス (originalNetworkId/transportStreamId/serviceId) が
// EPGと一致する既存予約だけ、開始時刻と長さをEPGに合わせる。
// 新規予約の自動作成はしない。ReservationFollowChanges=0で無効。
// 延長の上限は元の長さ+2時間。開始を大きく過去へは動かさない
// (既に始まっている番組へ寄せる場合も5分前まで)。
void CDataBroadcastingWV2::FollowReservationChanges()
{
    if (!BroadcastSettings::ParseBroadcastBool(this->GetIniItem(L"ReservationFollowChanges", L"1"), true))
    {
        return;
    }
    ULONGLONG tick = GetTickCount64();
    if (this->lastReservationFollowTick != 0 && tick - this->lastReservationFollowTick < 30000)
    {
        return;
    }
    // lastReservationFollowTickは処理完了後に立てる (失敗時は再試行)
    this->LoadReservations();
    nlohmann::json snapshot;
    {
        std::lock_guard<std::mutex> lock(this->reservationsMutex);
        snapshot = this->reservations;
    }
    if (!snapshot.is_array() || snapshot.empty())
    {
        this->lastReservationFollowTick = tick;
        return;
    }
    // EPG問い合わせが空振りした場合の材料 (現在サービスのキャッシュ)。
    nlohmann::json cache;
    nlohmann::json receiver;
    {
        std::lock_guard<std::mutex> lock(this->receiverSnapshotMutex);
        cache = this->epgCache;
        receiver = this->receiverSnapshot;
    }
    auto now = UnixMillisNow();
    struct Update { size_t index; long long oldStart; long long newStart; long long newDuration; };
    std::vector<Update> updates;
    for (size_t i = 0; i < snapshot.size(); i++)
    {
        auto&& r = snapshot[i];
        if (!r.is_object() || r.value("timed", false) || IsSeriesReservation(r))
        {
            continue;
        }
        if (!r.contains("eventId") || !r["eventId"].is_number_integer()
            || !r.contains("startTimeUnixMillis") || !r["startTimeUnixMillis"].is_number_integer())
        {
            continue;
        }
        long long eventId = r["eventId"].get<long long>();
        long long oldStart = r["startTimeUnixMillis"].get<long long>();
        long long oldDuration = ReservationIntField(r, "durationSeconds");
        if (eventId < 0 || eventId > 0xffff || oldStart <= 0
            || oldStart < now - 10 * 60 * 1000)
        {
            // 実行済み・失効間近の予約は追随しない。
            continue;
        }
        long long epgStart = 0;
        long long epgDuration = 0;
        TVTest::EpgEventQueryInfo query = {};
        query.NetworkID = (WORD)r.value("originalNetworkId", 0);
        query.TransportStreamID = (WORD)r.value("transportStreamId", 0);
        query.ServiceID = (WORD)r.value("serviceId", 0);
        query.Type = TVTest::EPG_EVENT_QUERY_EVENTID;
        query.EventID = (WORD)eventId;
        if (auto* event = this->m_pApp->GetEpgEventInfo(&query))
        {
            RunGuarded(this->m_pApp, L"FollowReservationChanges/EpgEvent", [this, event, eventId, &epgStart, &epgDuration]() {
                if ((long long)event->EventID == eventId)
                {
                    epgStart = EpgTimeToUnixMillis(event->StartTime);
                    epgDuration = (long long)event->Duration;
                }
            });
            this->m_pApp->FreeEpgEventInfo(event);
        }
        if (epgStart <= 0
            && receiver.value("originalNetworkId", -1) == r.value("originalNetworkId", -2)
            && receiver.value("transportStreamId", -1) == r.value("transportStreamId", -2)
            && receiver.value("serviceId", -1) == r.value("serviceId", -2))
        {
            for (auto&& program : cache)
            {
                if (program.value("eventId", -2LL) == eventId)
                {
                    epgStart = program.value("startTimeUnixMillis", 0LL);
                    epgDuration = program.value("durationSeconds", 0LL);
                    break;
                }
            }
            if (epgStart <= 0)
            {
                for (const char* key : { "currentProgram", "nextProgram" })
                {
                    auto program = receiver.value(key, nlohmann::json(nullptr));
                    if (program.is_object() && program.value("eventId", -2LL) == eventId)
                    {
                        epgStart = program.value("startTimeUnixMillis", 0LL);
                        epgDuration = program.value("durationSeconds", 0LL);
                        break;
                    }
                }
            }
        }
        if (epgStart <= 0)
        {
            continue;
        }
        long long newStart = epgStart;
        // 開始を大きく過去へ動かさない。繰り上がって既に始まっている
        // 場合でも、実行判定が拾える範囲 (5分前) までしか寄せない。
        if (newStart < oldStart && newStart < now - 5 * 60 * 1000)
        {
            newStart = now - 5 * 60 * 1000;
            if (newStart > oldStart)
            {
                newStart = oldStart;
            }
        }
        long long newDuration = oldDuration;
        if (epgDuration > 0 && epgDuration <= 7 * 24 * 60 * 60)
        {
            // 終了時刻をEPGに合わせ、開始を寄せた分は長さで吸収する。
            newDuration = (epgStart + epgDuration * 1000 - newStart) / 1000;
            if (oldDuration > 0 && newDuration > oldDuration + 2 * 60 * 60)
            {
                // 自動延長の上限は2時間。
                newDuration = oldDuration + 2 * 60 * 60;
            }
            if (oldDuration <= 0 && newDuration > 24 * 60 * 60)
            {
                newDuration = 24 * 60 * 60;
            }
            if (newDuration < 60)
            {
                newDuration = oldDuration > 0 ? oldDuration : 60;
            }
        }
        if (newStart != oldStart || newDuration != oldDuration)
        {
            updates.push_back({ i, oldStart, newStart, newDuration });
        }
    }
    if (updates.empty())
    {
        this->lastReservationFollowTick = tick;
        return;
    }
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(this->reservationsMutex);
        for (auto&& update : updates)
        {
            if (update.index >= this->reservations.size())
            {
                continue;
            }
            auto&& r = this->reservations[update.index];
            // 問い合わせ中に置換・追加されていたら触らない。
            if (!r.is_object() || r.value("timed", false)
                || ReservationIntField(r, "startTimeUnixMillis") != update.oldStart)
            {
                continue;
            }
            long long expire = ReservationIntField(r, "expireTimeUnixMillis");
            r["startTimeUnixMillis"] = update.newStart;
            if (update.newDuration > 0)
            {
                r["durationSeconds"] = update.newDuration;
            }
            if (expire > update.oldStart)
            {
                r["expireTimeUnixMillis"] = expire + (update.newStart - update.oldStart);
            }
            changed = true;
        }
    }
    if (changed)
    {
        this->SaveReservations();
        this->m_pApp->AddLog(L"予約の開始・長さをEPGの変更に追随させました。", TVTest::LOG_TYPE_INFORMATION);
    }
    this->lastReservationFollowTick = tick;
}

nlohmann::json CDataBroadcastingWV2::ReceiverSnapshot()
{
    std::lock_guard<std::mutex> lock(this->receiverSnapshotMutex);
    return this->receiverSnapshot;
}

nlohmann::json CDataBroadcastingWV2::SearchEpgCache(const std::string& query, int genreLevel1, size_t limit)
{
    // 空白区切りのAND検索。対象は現在サービスのEPGキャッシュ。
    std::vector<std::string> keywords;
    std::istringstream stream(FoldSearchText(query));
    std::string word;
    while (stream >> word)
    {
        keywords.push_back(word);
    }
    nlohmann::json results = nlohmann::json::array();
    std::lock_guard<std::mutex> lock(this->receiverSnapshotMutex);
    long long now = UnixMillisNow();
    for (auto&& item : this->epgCache)
    {
        if (results.size() >= std::min<size_t>(limit, 200))
        {
            break;
        }
        long long start = item.value("startTimeUnixMillis", 0LL);
        long long duration = item.value("durationSeconds", 0LL);
        if (start + duration * 1000 <= now)
        {
            continue;
        }
        if (genreLevel1 >= 0 && item.value("genreLevel1", -1) != genreLevel1)
        {
            continue;
        }
        std::string haystack = FoldSearchText(
            item.value("title", std::string()) + " " + item.value("text", std::string())
            + " " + item.value("extendedText", std::string())
            + " " + item.value("genreName", std::string()));
        bool match = true;
        for (auto&& keyword : keywords)
        {
            if (haystack.find(keyword) == std::string::npos)
            {
                match = false;
                break;
            }
        }
        if (match)
        {
            results.push_back(item);
        }
    }
    return results;
}

void CDataBroadcastingWV2::LoadViewingHistory()
{
    std::lock_guard<std::mutex> lock(this->receiverSnapshotMutex);
    if (this->viewingHistoryLoaded)
    {
        return;
    }
    nlohmann::json json;
    bool existed = false;
    if (!this->ReadJsonFileWithCorruptBackup(
            std::filesystem::path(this->baseDirectory) / L"viewing-history.json", json, existed))
    {
        return;
    }
    nlohmann::json loaded = nlohmann::json::array();
    if (json.is_array())
    {
        for (auto&& entry : json)
        {
            if (entry.is_object() && entry.contains("serviceId")
                && loaded.size() < 50)
            {
                loaded.push_back(entry);
            }
        }
    }
    this->viewingHistory = loaded;
    this->viewingHistoryLoaded = true;
}

void CDataBroadcastingWV2::SaveViewingHistory()
{
    nlohmann::json snapshot;
    {
        std::lock_guard<std::mutex> lock(this->receiverSnapshotMutex);
        snapshot = this->viewingHistory;
    }
    this->WriteTextFileAtomically(
        std::filesystem::path(this->baseDirectory) / L"viewing-history.json", SafeJsonDump(snapshot));
}

void CDataBroadcastingWV2::RecordViewingHistory()
{
    if (this->currentService.ServiceID == 0)
    {
        return;
    }
    this->LoadViewingHistory();
    nlohmann::json entry = {
        { "originalNetworkId", (int)this->currentChannel.NetworkID },
        { "transportStreamId", (int)this->currentChannel.TransportStreamID },
        { "serviceId", (int)this->currentService.ServiceID },
        { "serviceName", wstrArrayToUTF8String(this->currentService.szServiceName) },
        { "channelName", wstrArrayToUTF8String(this->currentChannel.szChannelName) },
        { "lastWatchedMs", UnixMillisNow() },
        { "watchCount", 1 },
    };
    {
        std::lock_guard<std::mutex> lock(this->receiverSnapshotMutex);
        nlohmann::json next = nlohmann::json::array();
        for (auto&& old : this->viewingHistory)
        {
            if (old.value("originalNetworkId", -1) == entry["originalNetworkId"]
                && old.value("transportStreamId", -1) == entry["transportStreamId"]
                && old.value("serviceId", -1) == entry["serviceId"])
            {
                entry["watchCount"] = old.value("watchCount", 1) + 1;
            }
            else if (next.size() < 49)
            {
                next.push_back(old);
            }
        }
        next.insert(next.begin(), entry);
        this->viewingHistory = next;
    }
    this->SaveViewingHistory();
}

nlohmann::json CDataBroadcastingWV2::StreamingLinksJson(const std::string& title)
{
    // ini StreamingLinkTemplates: "ラベル|https://...{title};..." 形式。
    // https以外と {title} の無いものは受け付けない。開くだけで連携はしない。
    nlohmann::json links = nlohmann::json::array();
    if (title.empty())
    {
        return links;
    }
    auto setting = wstrToUTF8String(this->GetIniItem(L"StreamingLinkTemplates", L"").c_str());
    std::istringstream stream(setting);
    std::string part;
    while (std::getline(stream, part, ';') && links.size() < 8)
    {
        auto sep = part.find('|');
        if (sep == std::string::npos || sep == 0)
        {
            continue;
        }
        std::string label = part.substr(0, sep);
        std::string url = part.substr(sep + 1);
        if (!url.starts_with("https://") || url.find("{title}") == std::string::npos)
        {
            continue;
        }
        std::string encoded = PercentEncode(title);
        size_t pos = 0;
        while ((pos = url.find("{title}", pos)) != std::string::npos)
        {
            url.replace(pos, 7, encoded);
            pos += encoded.size();
        }
        links.push_back({ { "label", label }, { "url", url } });
    }
    return links;
}

void CDataBroadcastingWV2::ShowChannelBanner()
{
    if (!this->webView)
    {
        return;
    }
    this->RefreshReceiverSnapshot(false);
    auto snapshot = this->ReceiverSnapshot();
    auto program = snapshot.value("currentProgram", nlohmann::json(nullptr));
    long long now = UnixMillisNow();
    int progress = 0;
    if (program.is_object())
    {
        long long start = program.value("startTimeUnixMillis", 0LL);
        long long duration = program.value("durationSeconds", 0LL);
        if (duration > 0 && now > start)
        {
            progress = (int)std::min<long long>(100, (now - start) * 100 / (duration * 1000));
        }
    }
    nlohmann::json msg = {
        { "type", "channelBanner" },
        { "serviceName", snapshot.value("serviceName", std::string()) },
        { "channelName", snapshot.value("channelName", std::string()) },
        { "title", program.is_object() ? program.value("title", std::string()) : "" },
        { "genreName", program.is_object() ? program.value("genreName", std::string()) : "" },
        { "genreColor", program.is_object() ? program.value("genreColor", std::string()) : "" },
        { "timeRange", program.is_object() ? program.value("timeRange", std::string()) : "" },
        { "progressPercent", progress },
        { "signalLabel", snapshot.contains("signal") ? snapshot["signal"].value("label", std::string()) : "" },
        { "program", program },
        { "logoDataUrl", LogoDataUrl(this->m_pApp, this->currentChannel.NetworkID,
              this->currentService.ServiceID) },
        { "timeoutMs", (int)this->GetIniItem(L"ChannelBannerTimeoutMs", 5000) },
    };
    auto wjson = utf8StrToWString(SafeJsonDump(msg).c_str());
    this->webView->PostWebMessageAsJson(wjson.c_str());
}

void CDataBroadcastingWV2::ShowProgramCard(
    const TVTest::ProgramGuideProgramInfo& program, bool tuneToDataBroadcasting)
{
    try
    {
    // 番組表で選んだ番組の案内カード。放送中の現在サービスなら
    // データ放送そのものも開く (番組表でdボタンを押した表示に相当)。
    long long startMs = EpgTimeToUnixMillis(program.StartTime);
    long long endMs = startMs + (long long)program.Duration * 1000;
    long long now = UnixMillisNow();
    bool onAir = startMs <= now && now < endMs;
    bool sameService = program.NetworkID == this->currentChannel.NetworkID
        && program.TransportStreamID == this->currentChannel.TransportStreamID
        && program.ServiceID == this->currentService.ServiceID;

    std::string title;
    std::string text;
    std::string genreName;
    std::string genreColor;
    nlohmann::json detail = nlohmann::json::object();
    TVTest::EpgEventQueryInfo query = {};
    query.NetworkID = program.NetworkID;
    query.TransportStreamID = program.TransportStreamID;
    query.ServiceID = program.ServiceID;
    query.Type = TVTest::EPG_EVENT_QUERY_EVENTID;
    query.EventID = program.EventID;
    // 詳細取得が失敗しても選局・有効化・dボタンは進める
    RunGuarded(this->m_pApp, L"ShowProgramCard/EpgDetail", [this, &query, &title, &text, &genreName, &genreColor, &detail, sameService]() {
        if (auto* event = this->m_pApp->GetEpgEventInfo(&query))
        {
            RunGuarded(this->m_pApp, L"ShowProgramCard/EpgEvent", [this, event, &title, &text, &genreName, &genreColor, &detail, sameService]() {
                title = event->pszEventName ? wstrToUTF8String(event->pszEventName) : "";
                text = event->pszEventText ? wstrToUTF8String(event->pszEventText) : "";
                if (event->ContentListLength > 0 && event->ContentList)
                {
                    int genre = event->ContentList[0].ContentNibbleLevel1 & 0x0f;
                    genreName = kGenreTable[genre].name;
                    genreColor = kGenreTable[genre].color;
                    detail["genreLevel1"] = genre;
                }
                AddEpgDetail(detail, event);
                detail["subtitleAvailable"] = sameService && this->currentService.SubtitlePID != 0;
            });
            this->m_pApp->FreeEpgEventInfo(event);
        }
    });

    RunGuarded(this->m_pApp, L"ShowProgramCard/TuneToService", [this, &program, tuneToDataBroadcasting, sameService]() {
        if (tuneToDataBroadcasting && !sameService)
        {
            this->TuneToService(program.NetworkID, program.TransportStreamID, program.ServiceID);
        }
    });
    RunGuarded(this->m_pApp, L"ShowProgramCard/EnablePlugin", [this]() {
        if (!this->m_pApp->IsPluginEnabled())
        {
            this->m_pApp->EnablePlugin(true);
        }
    });
    RunGuarded(this->m_pApp, L"ShowProgramCard/DataButton", [this, onAir, sameService, tuneToDataBroadcasting]() {
        if (onAir && (sameService || tuneToDataBroadcasting))
        {
            // 連動データ放送を開く
            this->OnCommand(IDC_KEY_D);
        }
    });
    if (!this->webView)
    {
        // 有効化直後はWebView生成が間に合わないことがある。その場合は
        // データ放送側の表示だけが残る (案内カードは次回から出る)。
        return;
    }
    std::string note;
    if (onAir)
    {
        note = "放送中です。データ放送はdボタンで表示できます。";
    }
    else if (startMs > now)
    {
        note = "放送前です。視聴・録画予約は番組表から行えます。";
    }
    else
    {
        note = "放送終了した番組です。";
    }
    nlohmann::json msg = {
        { "type", "programCard" },
        { "serviceName", sameService ? wstrArrayToUTF8String(this->currentService.szServiceName) : "" },
        { "title", title },
        { "text", text },
        { "genreName", genreName },
        { "genreColor", genreColor },
        { "timeRange", FormatClockJst(startMs) + "–" + FormatClockJst(endMs) },
        { "note", note },
        { "links", nlohmann::json::array() },
        { "program", detail },
        { "logoDataUrl", std::string() },
        { "recommendations", nlohmann::json::array() },
        { "timeoutMs", 15000 },
    };
    RunGuarded(this->m_pApp, L"ShowProgramCard/StreamingLinks", [this, &msg, &title]() {
        msg["links"] = this->StreamingLinksJson(title);
    });
    RunGuarded(this->m_pApp, L"ShowProgramCard/Logo", [this, &msg, &program, sameService]() {
        if (sameService)
        {
            msg["logoDataUrl"] = LogoDataUrl(this->m_pApp, program.NetworkID, program.ServiceID);
        }
    });
    RunGuarded(this->m_pApp, L"ShowProgramCard/Recommendations", [this, &msg]() {
        msg["recommendations"] = this->RecommendationsJson(5);
    });
    auto wjson = utf8StrToWString(SafeJsonDump(msg).c_str());
    this->webView->PostWebMessageAsJson(wjson.c_str());
    }
    catch (const std::exception& e)
    {
        LogCaughtException(this->m_pApp, L"ShowProgramCard", e);
    }
    catch (...)
    {
        LogCaughtUnknownException(this->m_pApp, L"ShowProgramCard");
    }
}


nlohmann::json CDataBroadcastingWV2::RecommendationsJson(size_t limit)
{
    // 視聴履歴のサービス傾向と、予約済み番組のジャンル傾向から自前生成する。
    // 対象は現在サービスのEPGキャッシュ。外部データは使わない。
    this->RefreshReceiverSnapshot(false);
    this->LoadViewingHistory();
    this->LoadReservations();
    nlohmann::json cache;
    nlohmann::json history;
    {
        std::lock_guard<std::mutex> lock(this->receiverSnapshotMutex);
        cache = this->epgCache;
        history = this->viewingHistory;
    }
    nlohmann::json reservations;
    {
        std::lock_guard<std::mutex> lock(this->reservationsMutex);
        reservations = this->reservations;
    }
    std::map<int, int> genreScore;
    std::set<int> reservedEventIds;
    for (auto&& reservation : reservations)
    {
        if (reservation.is_object() && reservation.contains("eventId")
            && reservation["eventId"].is_number())
        {
            reservedEventIds.insert(reservation["eventId"].get<int>());
        }
    }
    for (auto&& item : cache)
    {
        if (reservedEventIds.count(item.value("eventId", -1)))
        {
            genreScore[item.value("genreLevel1", -1)] += 3;
        }
    }
    int serviceWatchCount = 0;
    std::string serviceName = wstrArrayToUTF8String(this->currentService.szServiceName);
    for (auto&& entry : history)
    {
        if (entry.value("serviceName", std::string()) == serviceName)
        {
            serviceWatchCount = entry.value("watchCount", 0);
        }
    }
    long long now = UnixMillisNow();
    struct Scored { int score; long long start; nlohmann::json item; };
    std::vector<Scored> scored;
    for (auto&& item : cache)
    {
        long long start = item.value("startTimeUnixMillis", 0LL);
        long long duration = item.value("durationSeconds", 0LL);
        if (start + duration * 1000 <= now)
        {
            continue;
        }
        int score = 0;
        nlohmann::json reasons = nlohmann::json::array();
        if (serviceWatchCount > 0)
        {
            score += std::min(20, serviceWatchCount * 2);
            reasons.push_back("よく見るサービス");
        }
        int genre = item.value("genreLevel1", -1);
        if (genreScore[genre] > 0 && !reservedEventIds.count(item.value("eventId", -1)))
        {
            score += std::min(15, genreScore[genre] * 2);
            reasons.push_back(std::string("予約傾向: ")
                + item.value("genreName", std::string()));
        }
        if (score == 0)
        {
            continue;
        }
        if (start <= now)
        {
            score += 5;
            reasons.push_back("放送中");
        }
        else if (start - now <= 3600LL * 1000)
        {
            score += 3;
            reasons.push_back("まもなく開始");
        }
        nlohmann::json out = item;
        out.erase("extendedText");
        out["score"] = score;
        out["reasons"] = reasons;
        scored.push_back({ score, start, out });
    }
    std::sort(scored.begin(), scored.end(), [](const Scored& a, const Scored& b) {
        return a.score != b.score ? a.score > b.score : a.start < b.start;
    });
    nlohmann::json results = nlohmann::json::array();
    for (auto&& entry : scored)
    {
        if (results.size() >= std::min<size_t>(limit, 50))
        {
            break;
        }
        results.push_back(entry.item);
    }
    return results;
}

nlohmann::json CDataBroadcastingWV2::ReservationsJson()
{
    this->LoadReservations();
    nlohmann::json reservations;
    {
        std::lock_guard<std::mutex> lock(this->reservationsMutex);
        reservations = this->reservations;
    }
    nlohmann::json cache;
    {
        std::lock_guard<std::mutex> lock(this->receiverSnapshotMutex);
        cache = this->epgCache;
    }
    nlohmann::json results = nlohmann::json::array();
    for (auto&& reservation : reservations)
    {
        if (!reservation.is_object())
        {
            continue;
        }
        nlohmann::json item = reservation;
        if (item.value("kind", std::string()) == "record")
        {
            bool edcb = this->RecordingBackendIsEdcb();
            item["recordingBackend"] = edcb ? "edcb" : "internal";
            if (edcb && !item.contains("edcbStatus"))
            {
                item["edcbStatus"] = ReservationIntField(item, "startTimeUnixMillis") > 0
                    ? "pending" : "awaiting-next";
            }
        }
        if (item.value("timed", false))
        {
            long long start = ReservationIntField(item, "startTimeUnixMillis");
            long long duration = ReservationIntField(item, "durationSeconds");
            if (start > 0)
            {
                item["timeRange"] = FormatClockJst(start) + "–"
                    + FormatClockJst(start + duration * 1000);
            }
        }
        int eventId = item.value("eventId", -1);
        for (auto&& program : cache)
        {
            if (program.value("eventId", -2) == eventId)
            {
                item["title"] = program.value("title", std::string());
                item["timeRange"] = program.value("timeRange", std::string());
                item["genreName"] = program.value("genreName", std::string());
                break;
            }
        }
        results.push_back(item);
    }
    std::sort(results.begin(), results.end(), [](const nlohmann::json& a, const nlohmann::json& b) {
        return ReservationIntField(a, "startTimeUnixMillis")
            < ReservationIntField(b, "startTimeUnixMillis");
    });
    return results;
}

nlohmann::json CDataBroadcastingWV2::FavoritesJson()
{
    nlohmann::json results = nlohmann::json::array();
    TVTest::FavoriteList list = {};
    list.Size = sizeof(list);
    if (!this->m_pApp->GetFavoriteList(&list))
    {
        return results;
    }
    std::function<void(const TVTest::FavoriteItemInfo*, DWORD)> walk =
        [&](const TVTest::FavoriteItemInfo* items, DWORD count) {
            for (DWORD i = 0; items && i < count && results.size() < 500; i++)
            {
                auto& item = items[i];
                if (item.Type == TVTest::FAVORITE_ITEM_TYPE_FOLDER)
                {
                    walk(item.Folder.ItemList, item.Folder.ItemCount);
                }
                else if (item.Type == TVTest::FAVORITE_ITEM_TYPE_CHANNEL)
                {
                    results.push_back({
                        { "name", item.pszName ? wstrToUTF8String(item.pszName) : "" },
                        { "space", item.Channel.Space },
                        { "channel", item.Channel.Channel },
                        { "channelNo", item.Channel.ChannelNo },
                        { "originalNetworkId", (int)item.Channel.NetworkID },
                        { "transportStreamId", (int)item.Channel.TransportStreamID },
                        { "serviceId", (int)item.Channel.ServiceID },
                    });
                }
            }
        };
    walk(list.ItemList, list.ItemCount);
    this->m_pApp->FreeFavoriteList(&list);
    return results;
}

nlohmann::json CDataBroadcastingWV2::RecordingsJson()
{
    // ini RecordingDirectory 配下の録画ファイル一覧。削除はしない。
    // RecordingCleanupThresholdGB を下回ったら古い順の削除候補名だけ返す。
    nlohmann::json result = {
        { "directory", "" },
        { "recordings", nlohmann::json::array() },
        { "cleanupCandidates", nlohmann::json::array() },
    };
    auto directory = this->GetIniItem(L"RecordingDirectory", L"");
    if (directory.empty())
    {
        result["note"] = "RecordingDirectory が未設定です";
        return result;
    }
    result["directory"] = wstrToUTF8String(directory.c_str());
    struct Entry { std::string name; long long size; long long modifiedMs; };
    std::vector<Entry> entries;
    std::error_code ec;
    for (auto& entry : std::filesystem::directory_iterator(directory, ec))
    {
        if (entries.size() >= 1000 || !entry.is_regular_file(ec))
        {
            continue;
        }
        auto ext = entry.path().extension().wstring();
        for (auto& c : ext)
        {
            c = (WCHAR)std::towlower(c);
        }
        if (ext != L".ts" && ext != L".m2ts" && ext != L".mp4" && ext != L".mkv")
        {
            continue;
        }
        long long modifiedMs = 0;
        auto writeTime = entry.last_write_time(ec);
        if (!ec)
        {
            modifiedMs = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                writeTime.time_since_epoch()).count();
        }
        entries.push_back({
            wstrToUTF8String(entry.path().filename().wstring().c_str()),
            (long long)entry.file_size(ec),
            modifiedMs,
        });
    }
    std::sort(entries.begin(), entries.end(),
        [](const Entry& a, const Entry& b) { return a.modifiedMs > b.modifiedMs; });
    for (auto&& entry : entries)
    {
        if (result["recordings"].size() >= 200)
        {
            break;
        }
        result["recordings"].push_back({
            { "fileName", entry.name },
            { "sizeBytes", entry.size },
            { "modifiedMs", entry.modifiedMs },
        });
    }
    ULARGE_INTEGER freeBytes = {};
    if (GetDiskFreeSpaceExW(directory.c_str(), &freeBytes, nullptr, nullptr))
    {
        result["freeBytes"] = (long long)freeBytes.QuadPart;
        long long thresholdGb = this->GetIniItem(L"RecordingCleanupThresholdGB", 0);
        long long threshold = thresholdGb * 1024LL * 1024 * 1024;
        if (threshold > 0 && (long long)freeBytes.QuadPart < threshold)
        {
            long long needed = threshold - (long long)freeBytes.QuadPart;
            std::sort(entries.begin(), entries.end(),
                [](const Entry& a, const Entry& b) { return a.modifiedMs < b.modifiedMs; });
            for (auto&& entry : entries)
            {
                if (needed <= 0)
                {
                    break;
                }
                result["cleanupCandidates"].push_back(entry.name);
                needed -= entry.size;
            }
        }
    }
    return result;
}

void CDataBroadcastingWV2::ShowInfoList(
    const std::string& title, const nlohmann::json& lines, int timeoutMs)
{
    // 番組名等の文字列はTVTest APIがUnicodeへデコード済みのものを
    // そのまま渡す。ARIB外字の変換は表示を担うブラウザ側で行い、
    // ネイティブ側で二重変換しない (ネイティブ単独で番組名を描画する
    // 経路は無い)。
    if (!this->webView)
    {
        return;
    }
    nlohmann::json msg = {
        { "type", "infoList" },
        { "title", title },
        { "lines", lines },
        { "timeoutMs", timeoutMs },
    };
    auto wjson = utf8StrToWString(SafeJsonDump(msg).c_str());
    this->webView->PostWebMessageAsJson(wjson.c_str());
}

void CDataBroadcastingWV2::ShowRecommendations()
{
    nlohmann::json lines = nlohmann::json::array();
    for (auto&& item : this->RecommendationsJson(10))
    {
        std::string line = item.value("timeRange", std::string()) + " "
            + item.value("title", std::string());
        if (item.contains("reasons") && !item["reasons"].empty())
        {
            line += " (" + item["reasons"][0].get<std::string>() + ")";
        }
        lines.push_back(line);
    }
    if (lines.empty())
    {
        lines.push_back("おすすめはまだありません (視聴履歴・予約がたまると出ます)");
    }
    this->ShowInfoList("おすすめ番組", lines, 15000);
}

void CDataBroadcastingWV2::ShowViewingHistoryList()
{
    this->LoadViewingHistory();
    nlohmann::json history;
    {
        std::lock_guard<std::mutex> lock(this->receiverSnapshotMutex);
        history = this->viewingHistory;
    }
    nlohmann::json lines = nlohmann::json::array();
    for (auto&& entry : history)
    {
        if (lines.size() >= 15)
        {
            break;
        }
        lines.push_back(entry.value("serviceName", std::string())
            + " (" + std::to_string(entry.value("watchCount", 0)) + "回)");
    }
    if (lines.empty())
    {
        lines.push_back("視聴履歴はまだありません");
    }
    this->ShowInfoList("視聴履歴", lines, 15000);
}

void CDataBroadcastingWV2::ShowReservationList()
{
    nlohmann::json lines = nlohmann::json::array();
    for (auto&& item : this->ReservationsJson())
    {
        if (lines.size() >= 15)
        {
            break;
        }
        std::string line = item.value("kind", std::string()) == "record" ? "[録画] " : "[視聴] ";
        line += item.value("timeRange", std::string());
        if (!item.value("title", std::string()).empty())
        {
            line += " " + item.value("title", std::string());
        }
        if (item.value("series", false))
        {
            line += " (シリーズ)";
        }
        if (item.value("timed", false))
        {
            line += " (時刻指定)";
        }
        if (item.value("kind", std::string()) == "record"
            && item.value("recordingBackend", std::string()) == "edcb")
        {
            auto edcbStatus = item.value("edcbStatus", std::string());
            line += edcbStatus == "dispatched" ? " [EDCB渡し済み]"
                : edcbStatus == "failed" ? " [EDCB失敗]"
                : edcbStatus == "stale" ? " [EDCB要確認]"
                : edcbStatus == "awaiting-next" ? " [EDCB次回待ち]"
                : " [EDCB未送信]";
        }
        lines.push_back(line);
    }
    if (lines.empty())
    {
        lines.push_back("予約はありません");
    }
    this->ShowInfoList("予約一覧", lines, 15000);
}

void CDataBroadcastingWV2::ShowRecordingList()
{
    auto data = this->RecordingsJson();
    nlohmann::json lines = nlohmann::json::array();
    if (data.contains("note"))
    {
        lines.push_back(data.value("note", std::string()));
    }
    for (auto&& item : data["recordings"])
    {
        if (lines.size() >= 15)
        {
            break;
        }
        char sizeBuf[32];
        snprintf(sizeBuf, sizeof(sizeBuf), "%.1fGB",
            item.value("sizeBytes", 0LL) / 1073741824.0);
        lines.push_back(item.value("fileName", std::string()) + " (" + sizeBuf + ")");
    }
    if (!data["cleanupCandidates"].empty())
    {
        lines.push_back("残量低下: 古い録画 "
            + std::to_string(data["cleanupCandidates"].size()) + "件が削除候補です");
    }
    if (lines.empty())
    {
        lines.push_back("録画ファイルはありません");
    }
    this->ShowInfoList("録画一覧", lines, 15000);
}

// ---------------------------------------------------------------
// CSボード／受信機メッセージ／放送メール (お知らせ)。
// 本文はカード/CAS側で処理された結果を外部 (companion API) から
// 受け取る。TSのEMMセクション自体は解釈せず、鍵・復号には触れない。
// ---------------------------------------------------------------
namespace
{
bool NoticeKindValid(const std::string& kind)
{
    return kind == "cs-board" || kind == "receiver" || kind == "broadcast-mail";
}

const char* NoticeKindLabel(const std::string& kind)
{
    if (kind == "receiver") return "受信機メッセージ";
    if (kind == "broadcast-mail") return "放送メール";
    return "CSボード";
}

// 保存・投入の1件を検証して正規化する。不正ならfalse。
bool NormalizeNoticeJson(const nlohmann::json& input, nlohmann::json& out, std::string& error)
{
    if (!input.is_object())
    {
        error = "notice must be an object";
        return false;
    }
    auto kind = input.value("kind", std::string());
    if (kind == "csboard" || kind == "cs") kind = "cs-board";
    if (kind == "receiver-message") kind = "receiver";
    if (kind == "mail") kind = "broadcast-mail";
    if (!NoticeKindValid(kind))
    {
        error = "kind must be cs-board, receiver or broadcast-mail";
        return false;
    }
    auto textField = [&input](const char* key, size_t limit) -> std::string {
        if (!input.contains(key) || !input[key].is_string())
        {
            return std::string();
        }
        auto value = input[key].get<std::string>();
        if (value.size() > limit)
        {
            value.resize(limit);
        }
        return value;
    };
    auto title = textField("title", 512);
    auto body = textField("body", 8192);
    if (title.empty() && body.empty())
    {
        error = "title or body is required";
        return false;
    }
    long long received = UnixMillisNow();
    if (input.contains("receivedAtUnixMillis") && input["receivedAtUnixMillis"].is_number_integer())
    {
        auto value = input["receivedAtUnixMillis"].get<long long>();
        if (value > 0)
        {
            received = value;
        }
    }
    auto id = textField("id", 256);
    if (id.empty())
    {
        id = kind + ":" + std::to_string(received) + ":" + title + ":" + body;
        if (id.size() > 512)
        {
            id.resize(512);
        }
    }
    out = {
        { "id", id },
        { "kind", kind },
        { "title", title.empty() ? std::string(NoticeKindLabel(kind)) : title },
        { "body", body },
        { "receivedAtUnixMillis", received },
        { "read", input.value("read", false) },
        { "displayMode", input.value("displayMode", std::string()) == "manual" ? "manual" : "auto" },
    };
    auto source = textField("source", 256);
    if (!source.empty())
    {
        out["source"] = source;
    }
    return true;
}
} // namespace

void CDataBroadcastingWV2::LoadNotices()
{
    std::lock_guard<std::mutex> lock(this->noticesMutex);
    if (this->noticesLoaded)
    {
        return;
    }
    this->noticesLoaded = true;
    nlohmann::json json;
    bool existed = false;
    if (!this->ReadJsonFileWithCorruptBackup(
            std::filesystem::path(this->baseDirectory) / L"notices.json", json, existed)
        || !json.is_array())
    {
        return;
    }
    this->notices = nlohmann::json::array();
    for (auto&& item : json)
    {
        nlohmann::json notice;
        std::string error;
        if (NormalizeNoticeJson(item, notice, error) && this->notices.size() < 500)
        {
            bool duplicate = false;
            for (auto&& old : this->notices)
            {
                if (old.value("id", std::string()) == notice.value("id", std::string()))
                {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate)
            {
                this->notices.push_back(notice);
            }
        }
    }
}

void CDataBroadcastingWV2::SaveNotices()
{
    nlohmann::json snapshot;
    {
        std::lock_guard<std::mutex> lock(this->noticesMutex);
        snapshot = this->notices;
    }
    this->WriteTextFileAtomically(
        std::filesystem::path(this->baseDirectory) / L"notices.json", SafeJsonDump(snapshot));
}

nlohmann::json CDataBroadcastingWV2::NoticesJson()
{
    this->LoadNotices();
    nlohmann::json list;
    {
        std::lock_guard<std::mutex> lock(this->noticesMutex);
        list = this->notices;
    }
    std::sort(list.begin(), list.end(), [](const nlohmann::json& a, const nlohmann::json& b) {
        return a.value("receivedAtUnixMillis", 0LL) > b.value("receivedAtUnixMillis", 0LL);
    });
    int unread = 0;
    for (auto&& notice : list)
    {
        if (!notice.value("read", false))
        {
            unread++;
        }
    }
    return {
        { "type", "notices" },
        { "enabled", BroadcastSettings::ParseBroadcastBool(this->GetIniItem(L"CsBoardEnabled", L"1"), true) },
        { "unreadCount", unread },
        { "notices", list },
    };
}

bool CDataBroadcastingWV2::AddNotice(const nlohmann::json& input, std::string& error)
{
    if (!BroadcastSettings::ParseBroadcastBool(this->GetIniItem(L"CsBoardEnabled", L"1"), true))
    {
        error = "CS board is disabled (CsBoardEnabled=0)";
        return false;
    }
    nlohmann::json notice;
    if (!NormalizeNoticeJson(input, notice, error))
    {
        return false;
    }
    this->LoadNotices();
    bool added = false;
    {
        std::lock_guard<std::mutex> lock(this->noticesMutex);
        bool duplicate = false;
        for (auto&& old : this->notices)
        {
            if (old.value("id", std::string()) == notice.value("id", std::string()))
            {
                duplicate = true;
                break;
            }
        }
        if (!duplicate)
        {
            this->notices.push_back(notice);
            added = true;
            // 保持期限と件数上限で古いものから落とす
            long long retentionDays = this->GetIniItem(L"CsBoardRetentionDays", 30);
            long long limit = this->GetIniItem(L"CsBoardLimit", 100);
            if (limit < 1) limit = 1;
            if (limit > 500) limit = 500;
            long long cutoff = retentionDays > 0
                ? UnixMillisNow() - retentionDays * 24LL * 60 * 60 * 1000 : 0;
            std::sort(this->notices.begin(), this->notices.end(),
                [](const nlohmann::json& a, const nlohmann::json& b) {
                    return a.value("receivedAtUnixMillis", 0LL)
                        > b.value("receivedAtUnixMillis", 0LL);
                });
            nlohmann::json next = nlohmann::json::array();
            for (auto&& item : this->notices)
            {
                if ((long long)next.size() >= limit)
                {
                    break;
                }
                if (cutoff > 0 && item.value("receivedAtUnixMillis", 0LL) < cutoff)
                {
                    continue;
                }
                next.push_back(item);
            }
            this->notices = next;
        }
    }
    if (!added)
    {
        error = "duplicate";
        return false;
    }
    this->SaveNotices();
    // 自動表示: 全体設定と表示種別が許す場合だけUIスレッドへ回す
    if (BroadcastSettings::ParseBroadcastBool(this->GetIniItem(L"CsBoardAutoDisplay", L"1"), true)
        && notice.value("displayMode", std::string()) == "auto"
        && !notice.value("read", false)
        && this->hMessageWnd)
    {
        {
            std::lock_guard<std::mutex> lock(this->noticesMutex);
            this->pendingNoticeOverlay = notice;
        }
        PostMessageW(this->hMessageWnd, WM_APP_NOTICE, 0, 0);
    }
    return true;
}

int CDataBroadcastingWV2::MarkNoticesRead(const nlohmann::json& ids)
{
    this->LoadNotices();
    int marked = 0;
    {
        std::lock_guard<std::mutex> lock(this->noticesMutex);
        for (auto&& notice : this->notices)
        {
            if (notice.value("read", false))
            {
                continue;
            }
            bool target = !ids.is_array() || ids.empty();
            if (!target)
            {
                for (auto&& id : ids)
                {
                    if (id.is_string()
                        && id.get<std::string>() == notice.value("id", std::string()))
                    {
                        target = true;
                        break;
                    }
                }
            }
            if (target)
            {
                notice["read"] = true;
                marked++;
            }
        }
    }
    if (marked > 0)
    {
        this->SaveNotices();
    }
    return marked;
}

void CDataBroadcastingWV2::ShowCsBoard()
{
    auto data = this->NoticesJson();
    nlohmann::json lines = nlohmann::json::array();
    for (auto&& notice : data["notices"])
    {
        if (lines.size() >= 15)
        {
            break;
        }
        std::string line = notice.value("read", false) ? "" : "[未読] ";
        line += "[" + std::string(NoticeKindLabel(notice.value("kind", std::string()))) + "] ";
        line += notice.value("title", std::string());
        auto body = notice.value("body", std::string());
        if (!body.empty())
        {
            line += " - " + body.substr(0, 240);
        }
        lines.push_back(line);
    }
    if (lines.empty())
    {
        lines.push_back("お知らせはまだありません");
    }
    int timeoutMs = this->GetIniItem(L"CsBoardTimeoutMs", 15000);
    if (timeoutMs < 1000) timeoutMs = 1000;
    if (timeoutMs > 120000) timeoutMs = 120000;
    this->ShowInfoList("CSボード", lines, timeoutMs);
    // 一覧を開いたら既読にする (未読印は今回の表示に残る)
    this->MarkNoticesRead(nlohmann::json::array());
}

void CDataBroadcastingWV2::ShowPendingNoticeOverlay()
{
    nlohmann::json notice;
    {
        std::lock_guard<std::mutex> lock(this->noticesMutex);
        notice = this->pendingNoticeOverlay;
        this->pendingNoticeOverlay = nlohmann::json();
    }
    if (!notice.is_object())
    {
        return;
    }
    nlohmann::json lines = nlohmann::json::array();
    lines.push_back(notice.value("title", std::string()));
    auto body = notice.value("body", std::string());
    if (!body.empty())
    {
        lines.push_back(body.substr(0, 480));
    }
    int timeoutMs = this->GetIniItem(L"CsBoardTimeoutMs", 15000);
    if (timeoutMs < 1000) timeoutMs = 1000;
    if (timeoutMs > 120000) timeoutMs = 120000;
    this->ShowInfoList(
        NoticeKindLabel(notice.value("kind", std::string())), lines, timeoutMs);
}

bool CDataBroadcastingWV2::OnProgramGuideCommand(
    UINT Command, const TVTest::ProgramGuideCommandParam* pParam)
{
    if (Command != ID_PROGRAMGUIDE_DATA_INFO || !pParam)
    {
        return false;
    }
    // ini EpgDataButtonAction=tune の場合は選局してデータ放送を開く
    bool tune = this->GetIniItem(L"EpgDataButtonAction", L"info") == L"tune";
    this->ShowProgramCard(pParam->Program, tune);
    return true;
}

int CDataBroadcastingWV2::OnProgramGuideProgramInitializeMenu(
    const TVTest::ProgramGuideProgramInfo* pProgramInfo,
    const TVTest::ProgramGuideProgramInitializeMenuInfo* pInfo)
{
    if (!pInfo || !pInfo->hmenu)
    {
        return 0;
    }
    this->programGuideMenuBase = pInfo->Command;
    AppendMenuW(pInfo->hmenu, MF_STRING, pInfo->Command + ID_PROGRAMGUIDE_MENU_DATA_INFO,
        L"データ放送・番組案内を表示");
    AppendMenuW(pInfo->hmenu, MF_STRING, pInfo->Command + ID_PROGRAMGUIDE_MENU_TUNE_DATA,
        L"選局してデータ放送を表示");
    return 2;
}

bool CDataBroadcastingWV2::OnProgramGuideProgramMenuSelected(
    const TVTest::ProgramGuideProgramInfo* pProgramInfo, UINT Command)
{
    if (!pProgramInfo)
    {
        return false;
    }
    // 選択通知のCommandが相対値か絶対値かは版により得るため両対応にする
    if (this->programGuideMenuBase != 0 && Command > this->programGuideMenuBase)
    {
        Command -= this->programGuideMenuBase;
    }
    if (Command == ID_PROGRAMGUIDE_MENU_DATA_INFO)
    {
        this->ShowProgramCard(*pProgramInfo, false);
        return true;
    }
    if (Command == ID_PROGRAMGUIDE_MENU_TUNE_DATA)
    {
        this->ShowProgramCard(*pProgramInfo, true);
        return true;
    }
    return false;
}

void CDataBroadcastingWV2::QueueCompanionMessage(const nlohmann::json& message)
{
    {
        std::lock_guard<std::mutex> lock(this->companionQueueMutex);
        if (this->companionQueue.size() < 64)
        {
            this->companionQueue.push_back(message);
        }
    }
    if (this->hMessageWnd)
    {
        PostMessageW(this->hMessageWnd, WM_APP_COMPANION, 0, 0);
    }
}

void CDataBroadcastingWV2::ProcessCompanionQueue()
{
    std::vector<nlohmann::json> queue;
    {
        std::lock_guard<std::mutex> lock(this->companionQueueMutex);
        queue.swap(this->companionQueue);
    }
    for (auto&& message : queue)
    {
      RunGuarded(this->m_pApp, L"ProcessCompanionQueue/Message", [this, &message]() {
        auto type = message.value("type", std::string());
        if (type == "launch")
        {
            auto url = message.value("url", std::string());
            if (url.starts_with("http://") || url.starts_with("https://"))
            {
                this->LaunchHtml5({
                    { "profile", "hybridcast" },
                    { "url", url },
                    { "organizationId", message.value("organizationId", 0) },
                    { "applicationId", message.value("applicationId", 0) },
                    { "controlCode", 1 },
                    { "applicationType", 0x10 },
                    { "priority", 0 },
                    { "boundaries", nlohmann::json::array() },
                    { "unmanaged", true },
                });
            }
        }
        else if (type == "tune")
        {
            this->TuneToService(
                message.value("originalNetworkId", 0),
                message.value("transportStreamId", 0),
                message.value("serviceId", 0));
        }
        else if (type == "key")
        {
            auto name = message.value("name", std::string());
            bool valid = !name.empty() && name.size() <= 32
                && std::all_of(name.begin(), name.end(), [](unsigned char c) {
                    return std::isalnum(c) || c == '_';
                });
            if (valid)
            {
                this->PostToHtml5({ { "type", "key" }, { "name", name }, { "action", "press" } });
            }
        }
        else
        {
            // その他のメッセージはHTML5アプリケーションへ渡す
            this->PostToHtml5({ { "type", "companionMessage" }, { "data", message } });
        }
      });
    }
}

void CDataBroadcastingWV2::BroadcastCompanion(const nlohmann::json& message)
{
    if (!message.is_object())
    {
        return;
    }
    std::vector<SOCKET> clients;
    {
        std::lock_guard<std::mutex> lock(this->companionClientsMutex);
        clients = this->companionClients;
    }
    auto payload = SafeJsonDump(message);
    std::lock_guard<std::mutex> lock(this->companionSendMutex);
    for (auto client : clients)
    {
        SendWebSocketFrame(client, 0x1, payload);
    }
}

void CDataBroadcastingWV2::HandleCompanionClient(SOCKET client, std::string token)
{
    // どの経路・例外でもソケットとクライアント一覧を後始末する
    struct CompanionClientGuard
    {
        CDataBroadcastingWV2* self;
        SOCKET client;
        bool registered = false;
        ~CompanionClientGuard()
        {
            if (registered)
            {
                std::lock_guard<std::mutex> lock(self->companionClientsMutex);
                self->companionClients.erase(
                    std::remove(self->companionClients.begin(), self->companionClients.end(), client),
                    self->companionClients.end());
            }
            shutdown(client, SD_BOTH);
            closesocket(client);
        }
    };
    CompanionClientGuard clientGuard{ this, client };
    try
    {
    std::string request;
    char buffer[8192];
    size_t headerEnd = std::string::npos;
    while (request.size() < 65536 && (headerEnd = request.find("\r\n\r\n")) == std::string::npos)
    {
        int received = recv(client, buffer, sizeof(buffer), 0);
        if (received <= 0)
        {
            return;
        }
        request.append(buffer, (size_t)received);
    }
    if (headerEnd == std::string::npos)
    {
        return;
    }
    auto head = request.substr(0, headerEnd);
    auto body = request.substr(headerEnd + 4);
    std::istringstream firstLine(head);
    std::string method, path;
    firstLine >> method >> path;
    // クエリ文字列を分離する (番組検索用)
    std::string queryString;
    {
        auto queryPos = path.find('?');
        if (queryPos != std::string::npos)
        {
            queryString = path.substr(queryPos + 1);
            path.resize(queryPos);
        }
    }
    auto queryParam = [&queryString](const std::string& name) -> std::string {
        std::istringstream stream(queryString);
        std::string pair;
        while (std::getline(stream, pair, '&'))
        {
            auto eq = pair.find('=');
            if (eq == std::string::npos || pair.substr(0, eq) != name)
            {
                continue;
            }
            std::string value = pair.substr(eq + 1);
            std::string decoded;
            for (size_t i = 0; i < value.size(); i++)
            {
                if (value[i] == '+')
                {
                    decoded += ' ';
                }
                else if (value[i] == '%' && i + 2 < value.size())
                {
                    auto hexValue = [](char c) -> int {
                        if (c >= '0' && c <= '9') return c - '0';
                        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                        return -1;
                    };
                    int hi = hexValue(value[i + 1]);
                    int lo = hexValue(value[i + 2]);
                    if (hi >= 0 && lo >= 0)
                    {
                        decoded += (char)(hi * 16 + lo);
                        i += 2;
                    }
                    else
                    {
                        decoded += value[i];
                    }
                }
                else
                {
                    decoded += value[i];
                }
            }
            return decoded;
        }
        return std::string();
    };
    auto headers = ParseHttpHeaders(head);
    bool publicPath = (method == "GET" && path == "/companion/description.xml")
        || (method == "GET" && path == "/apps");
    if (!token.empty() && !publicPath)
    {
        auto authorization = headers.count("authorization") ? headers["authorization"] : std::string();
        auto headerToken = headers.count("x-companion-token") ? headers["x-companion-token"] : std::string();
        if (authorization != "Bearer " + token && headerToken != token)
        {
            SendAll(client, "HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
    }
    size_t contentLength = 0;
    if (headers.count("content-length"))
    {
        try { contentLength = (size_t)std::stoull(headers["content-length"]); } catch (...) {}
    }
    if (contentLength > 1024 * 1024)
    {
        return;
    }
    while (body.size() < contentLength)
    {
        int received = recv(client, buffer, (int)std::min(sizeof(buffer), contentLength - body.size()), 0);
        if (received <= 0)
        {
            return;
        }
        body.append(buffer, (size_t)received);
    }
    auto sendJson = [client](const nlohmann::json& json) {
        auto payload = SafeJsonDump(json);
        SendAll(client, "HTTP/1.1 200 OK\r\nContent-Type: application/json; charset=utf-8\r\nContent-Length: "
            + std::to_string(payload.size()) + "\r\nConnection: close\r\n\r\n" + payload);
    };
    auto sendJsonStatus = [client](const char* status, const nlohmann::json& json) {
        auto payload = SafeJsonDump(json);
        SendAll(client, std::string("HTTP/1.1 ") + status
            + "\r\nContent-Type: application/json; charset=utf-8\r\nContent-Length: "
            + std::to_string(payload.size()) + "\r\nConnection: close\r\n\r\n" + payload);
    };
    if (method == "GET" && path == "/companion/status")
    {
        sendJson(this->CompanionStatus());
    }
    else if (method == "GET" && path == "/companion/program")
    {
        auto snapshot = this->ReceiverSnapshot();
        auto current = snapshot.value("currentProgram", nlohmann::json(nullptr));
        sendJson({
            { "type", "program" },
            { "serviceName", snapshot.value("serviceName", std::string()) },
            { "channelName", snapshot.value("channelName", std::string()) },
            { "currentProgram", current },
            { "nextProgram", snapshot.value("nextProgram", nlohmann::json(nullptr)) },
            { "links", current.is_object()
                ? this->StreamingLinksJson(current.value("title", std::string()))
                : nlohmann::json::array() },
            { "updatedAtUnixMillis", snapshot.value("updatedAtUnixMillis", 0LL) },
        });
    }
    else if (method == "GET" && path == "/companion/signal")
    {
        auto snapshot = this->ReceiverSnapshot();
        sendJson({
            { "type", "signal" },
            { "signal", snapshot.value("signal", nlohmann::json(nullptr)) },
            { "updatedAtUnixMillis", snapshot.value("updatedAtUnixMillis", 0LL) },
        });
    }
    else if (method == "GET" && path == "/companion/history")
    {
        this->LoadViewingHistory();
        nlohmann::json history;
        {
            std::lock_guard<std::mutex> lock(this->receiverSnapshotMutex);
            history = this->viewingHistory;
        }
        sendJson({ { "type", "history" }, { "history", history } });
    }
    else if (method == "GET" && path == "/companion/search")
    {
        int genre = -1;
        try { genre = std::stoi(queryParam("genre")); } catch (...) {}
        sendJson({
            { "type", "search" },
            { "scope", "currentService" },
            { "results", this->SearchEpgCache(queryParam("q"), genre, 50) },
        });
    }
    else if (method == "GET" && path == "/companion/recommendations")
    {
        sendJson({
            { "type", "recommendations" },
            { "scope", "currentService" },
            { "results", this->RecommendationsJson(20) },
        });
    }
    else if (method == "GET" && path == "/companion/reservations")
    {
        sendJson({ { "type", "reservations" }, { "reservations", this->ReservationsJson() } });
    }
    else if (method == "GET" && path == "/companion/recordings/thumbnail")
    {
        // 録画サムネイル。認証はrecordingsと同じ共通チェックを通る。
        // RecordingDirectory直下の同名画像 (.thumb付き含む) だけを返し、
        // パストラバーサルはファイル名検証と正規化後プレフィックス確認で防ぐ。
        auto name = queryParam("name");
        auto directory = TrimWideSetting(this->GetIniItem(L"RecordingDirectory", L""));
        bool validName = !name.empty() && name.size() <= 512
            && name.find('/') == std::string::npos
            && name.find('\\') == std::string::npos
            && name.find(':') == std::string::npos
            && name != "." && name != ".."
            && std::all_of(name.begin(), name.end(), [](unsigned char c) { return c >= 0x20; });
        std::string image;
        std::string contentType;
        if (validName && !directory.empty())
        {
            auto wideName = utf8StrToWString(name.c_str());
            auto stem = std::filesystem::path(wideName).stem().wstring();
            std::vector<std::wstring> candidates;
            for (auto&& base : { stem, wideName })
            {
                for (const wchar_t* suffix : { L".thumb.jpg", L".thumb.png", L".thumb.webp",
                        L".jpg", L".png", L".webp" })
                {
                    auto candidate = base + suffix;
                    if (std::find(candidates.begin(), candidates.end(), candidate) == candidates.end())
                    {
                        candidates.push_back(candidate);
                    }
                }
            }
            std::error_code ec;
            auto canonicalDirectory = std::filesystem::weakly_canonical(
                std::filesystem::path(directory), ec);
            auto lowerWide = [](std::wstring value) {
                for (auto& c : value)
                {
                    c = (WCHAR)std::towlower(c);
                }
                return value;
            };
            auto directoryPrefix = lowerWide(canonicalDirectory.wstring());
            if (!directoryPrefix.empty() && directoryPrefix.back() != L'\\')
            {
                directoryPrefix += L'\\';
            }
            for (auto&& candidate : candidates)
            {
                ec.clear();
                auto fullPath = std::filesystem::weakly_canonical(
                    std::filesystem::path(directory) / candidate, ec);
                if (ec || lowerWide(fullPath.wstring()).rfind(directoryPrefix, 0) != 0
                    || !std::filesystem::is_regular_file(fullPath, ec))
                {
                    continue;
                }
                auto size = std::filesystem::file_size(fullPath, ec);
                if (ec || size == 0 || size > 16 * 1024 * 1024)
                {
                    continue;
                }
                std::ifstream ifs(fullPath, std::ios::binary);
                if (!ifs)
                {
                    continue;
                }
                image.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
                if (image.empty() || image.size() > 16 * 1024 * 1024)
                {
                    image.clear();
                    continue;
                }
                auto extension = lowerWide(fullPath.extension().wstring());
                contentType = extension == L".png" ? "image/png"
                    : extension == L".webp" ? "image/webp" : "image/jpeg";
                break;
            }
        }
        if (image.empty())
        {
            sendJsonStatus("404 Not Found", { { "ok", false }, { "error", "thumbnail not found" } });
        }
        else
        {
            SendAll(client, "HTTP/1.1 200 OK\r\nContent-Type: " + contentType
                + "\r\nContent-Length: " + std::to_string(image.size())
                + "\r\nConnection: close\r\n\r\n");
            SendAll(client, image);
        }
    }
    else if (method == "GET" && path == "/companion/recordings")
    {
        auto data = this->RecordingsJson();
        data["type"] = "recordings";
        sendJson(data);
    }
    else if (method == "GET" && path == "/companion/favorites")
    {
        sendJson({ { "type", "favorites" }, { "favorites", this->FavoritesJson() } });
    }
    else if (method == "GET" && path == "/companion/description.xml")
    {
        std::string xml = "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
            "<root xmlns=\"urn:schemas-upnp-org:device-1-0\"><specVersion><major>1</major><minor>0</minor></specVersion>"
            "<device><deviceType>urn:dial-multiscreen-org:device:dial:1</deviceType>"
            "<friendlyName>TVTDataBroadcastingHybrid</friendlyName>"
            "<manufacturer>TVTDataBroadcastingHybrid</manufacturer>"
            "<modelName>TVTDataBroadcastingHybrid</modelName>"
            "<UDN>uuid:" + this->GetOrCreateCompanionUdn() + "</UDN></device></root>";
        auto host = headers.count("host") ? headers["host"] : std::string("127.0.0.1");
        SendAll(client, "HTTP/1.1 200 OK\r\nContent-Type: text/xml; charset=utf-8\r\n"
            "Application-URL: http://" + host + "/apps\r\nContent-Length: "
            + std::to_string(xml.size()) + "\r\nConnection: close\r\n\r\n" + xml);
    }
    else if (method == "GET" && path == "/apps")
    {
        auto host = headers.count("host") ? headers["host"] : std::string("127.0.0.1");
        std::string xml = "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
            "<apps><app><name>TVTDataBroadcastingHybrid</name>"
            "<url>http://" + host + "/apps/TVTDataBroadcastingHybrid</url></app></apps>";
        SendAll(client, "HTTP/1.1 200 OK\r\nContent-Type: text/xml; charset=utf-8\r\nContent-Length: "
            + std::to_string(xml.size()) + "\r\nConnection: close\r\n\r\n" + xml);
    }
    else if ((method == "POST" || method == "GET") && path.rfind("/apps/", 0) == 0)
    {
        // DIAL形式の起動。URLはクエリまたはJSON本文のurlで受ける
        std::string url = queryParam("url");
        if (url.empty() && !body.empty())
        {
            try { url = nlohmann::json::parse(body).value("url", std::string()); } catch (...) {}
        }
        if (url.starts_with("http://") || url.starts_with("https://"))
        {
            bool queued = this->TryQueueCompanionMessage({ { "type", "launch" }, { "url", url } });
            SendAll(client, std::string("HTTP/1.1 ") + (queued ? "201 Created" : "503 Service Unavailable")
                + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        }
        else
        {
            SendAll(client, "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        }
    }
    else if (method == "POST" && path == "/companion/reservations/timed")
    {
        // 時刻指定予約。認証は他のcompanion APIと同じ (トークン必須時は
        // 上の共通チェックで弾かれる)。番組 (eventId) ではなく時刻で
        // 実行し、EPG変更への追随はしない (timed=trueで保持)。
        try
        {
            auto requestJson = nlohmann::json::parse(body);
            if (!requestJson.is_object())
            {
                throw std::runtime_error("body must be an object");
            }
            // サービス指定は平坦なキーでも service オブジェクトでも受ける。
            auto service = requestJson.value("service", nlohmann::json::object());
            if (!service.is_object())
            {
                throw std::runtime_error("service must be an object");
            }
            auto intField = [&requestJson, &service](const char* key) -> long long {
                const nlohmann::json* source = nullptr;
                if (requestJson.contains(key))
                {
                    source = &requestJson;
                }
                else if (service.contains(key))
                {
                    source = &service;
                }
                if (!source || !(*source)[key].is_number_integer())
                {
                    throw std::runtime_error(std::string(key) + " must be an integer");
                }
                return (*source)[key].get<long long>();
            };
            nlohmann::json reservation = {
                { "kind", requestJson.value("kind", std::string()) },
                { "originalNetworkId", intField("originalNetworkId") },
                { "transportStreamId", intField("transportStreamId") },
                { "serviceId", intField("serviceId") },
                { "startTimeUnixMillis", intField("startTimeUnixMillis") },
                { "durationSeconds", intField("durationSeconds") },
                { "timed", true },
                { "series", false },
                { "eventId", nullptr },
            };
            if (requestJson.contains("title") && requestJson["title"].is_string())
            {
                auto title = requestJson["title"].get<std::string>();
                if (title.size() > 256)
                {
                    throw std::runtime_error("title is too long");
                }
                reservation["title"] = title;
            }
            long long start = reservation["startTimeUnixMillis"].get<long long>();
            long long now = UnixMillisNow();
            if (start < now - 10 * 60 * 1000 || start > now + 366LL * 24 * 60 * 60 * 1000)
            {
                throw std::runtime_error("startTimeUnixMillis is out of range");
            }
            std::string error;
            if (!this->ValidateReservationForStorage(reservation, error))
            {
                throw std::runtime_error(error);
            }
            bool edcbRecord = reservation.value("kind", std::string()) == "record"
                && this->RecordingBackendIsEdcb();
            if (edcbRecord)
            {
                // 実際の送信はタイマー側 (TVTest APIで番組名等を引くため)。
                // ここでは未送信として登録し、状態は一覧APIで確認できる。
                reservation["edcbStatus"] = "pending";
            }
            this->LoadReservations();
            nlohmann::json conflicts;
            bool full = false;
            {
                std::lock_guard<std::mutex> lock(this->reservationsMutex);
                if (this->reservations.size() >= 256)
                {
                    full = true;
                }
                else
                {
                    auto next = this->reservations;
                    next.push_back(reservation);
                    conflicts = this->FindReservationConflicts(next);
                    this->reservations = next;
                }
            }
            if (full)
            {
                sendJsonStatus("409 Conflict", { { "ok", false }, { "error", "reservation list is full" } });
            }
            else
            {
                this->SaveReservations();
                sendJsonStatus("201 Created", {
                    { "ok", true },
                    { "reservation", reservation },
                    { "conflicts", conflicts },
                    { "recordingBackend", edcbRecord ? "edcb" : "internal" },
                });
            }
        }
        catch (const std::exception& e)
        {
            sendJsonStatus("400 Bad Request", { { "ok", false }, { "error", e.what() } });
        }
        catch (...)
        {
            sendJsonStatus("400 Bad Request", { { "ok", false }, { "error", "invalid request" } });
        }
    }
    else if (method == "GET" && path == "/companion/notices")
    {
        sendJson(this->NoticesJson());
    }
    else if (method == "POST" && path == "/companion/notices")
    {
        // CSボード等のお知らせ投入口。本文はカード/CAS側で処理された
        // 結果を受け取る前提で、ここでは検証・保持・表示だけを行う。
        try
        {
            auto requestJson = nlohmann::json::parse(body);
            std::string error;
            if (this->AddNotice(requestJson, error))
            {
                sendJsonStatus("201 Created", { { "ok", true }, { "unreadCount", this->NoticesJson().value("unreadCount", 0) } });
            }
            else if (error == "duplicate")
            {
                sendJson({ { "ok", true }, { "duplicate", true } });
            }
            else
            {
                sendJsonStatus("400 Bad Request", { { "ok", false }, { "error", error } });
            }
        }
        catch (...)
        {
            sendJsonStatus("400 Bad Request", { { "ok", false }, { "error", "invalid request" } });
        }
    }
    else if (method == "POST" && path == "/companion/notices/read")
    {
        try
        {
            auto requestJson = body.empty() ? nlohmann::json::object() : nlohmann::json::parse(body);
            auto ids = requestJson.value("ids", nlohmann::json::array());
            int marked = this->MarkNoticesRead(ids.is_array() ? ids : nlohmann::json::array());
            sendJson({ { "ok", true }, { "markedRead", marked } });
        }
        catch (...)
        {
            sendJsonStatus("400 Bad Request", { { "ok", false }, { "error", "invalid request" } });
        }
    }
    else if (method == "POST" && path == "/companion/message")
    {
        try
        {
            auto message = nlohmann::json::parse(body);
            std::string error;
            if (!this->ValidateCompanionMessage(message, error))
            {
                auto payload = SafeJsonDump(nlohmann::json{ { "ok", false }, { "error", error } });
                SendAll(client, "HTTP/1.1 400 Bad Request\r\nContent-Type: application/json; charset=utf-8\r\nContent-Length: "
                    + std::to_string(payload.size()) + "\r\nConnection: close\r\n\r\n" + payload);
            }
            else if (this->TryQueueCompanionMessage(message))
            {
                sendJson({ { "ok", true } });
            }
            else
            {
                auto payload = SafeJsonDump(nlohmann::json{ { "ok", false }, { "error", "queue full" } });
                SendAll(client, "HTTP/1.1 503 Service Unavailable\r\nContent-Type: application/json; charset=utf-8\r\nContent-Length: "
                    + std::to_string(payload.size()) + "\r\nConnection: close\r\n\r\n" + payload);
            }
        }
        catch (...)
        {
            sendJson({ { "ok", false } });
        }
    }
    else if (method == "GET" && path == "/companion/ws"
        && LowerAscii(headers.count("upgrade") ? headers["upgrade"] : std::string()) == "websocket"
        && headers.count("sec-websocket-key"))
    {
        auto accept = Base64Encode(Sha1(headers["sec-websocket-key"] + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"));
        SendAll(client, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " + accept + "\r\n\r\n");
        {
            std::lock_guard<std::mutex> lock(this->companionClientsMutex);
            this->companionClients.push_back(client);
            clientGuard.registered = true;
        }
        {
            std::lock_guard<std::mutex> lock(this->companionSendMutex);
            SendWebSocketFrame(client, 0x1, SafeJsonDump(this->CompanionStatus()));
        }
        std::string pending = body;
        auto lastPing = GetTickCount64();
        bool open = true;
        while (open && this->companionRunning)
        {
            fd_set readSet;
            FD_ZERO(&readSet);
            FD_SET(client, &readSet);
            timeval timeout = { 1, 0 };
            int selected = select(0, &readSet, nullptr, nullptr, &timeout);
            if (selected < 0)
            {
                break;
            }
            if (GetTickCount64() - lastPing >= 30000)
            {
                std::lock_guard<std::mutex> lock(this->companionSendMutex);
                if (!SendWebSocketFrame(client, 0x9, ""))
                {
                    break;
                }
                lastPing = GetTickCount64();
            }
            if (selected == 0)
            {
                continue;
            }
            int received = recv(client, buffer, sizeof(buffer), 0);
            if (received <= 0)
            {
                break;
            }
            pending.append(buffer, (size_t)received);
            while (pending.size() >= 2)
            {
                unsigned char opcode = (unsigned char)pending[0] & 0x0f;
                bool masked = ((unsigned char)pending[1] & 0x80) != 0;
                uint64_t length = (unsigned char)pending[1] & 0x7f;
                size_t pos = 2;
                if (length == 126)
                {
                    if (pending.size() < pos + 2) break;
                    length = ((uint64_t)(unsigned char)pending[pos] << 8) | (unsigned char)pending[pos + 1];
                    pos += 2;
                }
                else if (length == 127)
                {
                    if (pending.size() < pos + 8) break;
                    length = 0;
                    for (int i = 0; i < 8; i++)
                    {
                        length = (length << 8) | (unsigned char)pending[pos + i];
                    }
                    pos += 8;
                }
                if (length > 1024 * 1024)
                {
                    open = false;
                    break;
                }
                unsigned char mask[4] = {};
                if (masked)
                {
                    if (pending.size() < pos + 4) break;
                    memcpy(mask, pending.data() + pos, 4);
                    pos += 4;
                }
                if (pending.size() < pos + (size_t)length)
                {
                    break;
                }
                std::string payload = pending.substr(pos, (size_t)length);
                if (masked)
                {
                    for (size_t i = 0; i < payload.size(); i++)
                    {
                        payload[i] = (char)((unsigned char)payload[i] ^ mask[i % 4]);
                    }
                }
                pending.erase(0, pos + (size_t)length);
                if (opcode == 0x8)
                {
                    open = false;
                }
                else if (opcode == 0x9)
                {
                    std::lock_guard<std::mutex> lock(this->companionSendMutex);
                    SendWebSocketFrame(client, 0xA, payload);
                }
                else if (opcode == 0x1)
                {
                    try
                    {
                        auto message = nlohmann::json::parse(payload);
                        if (message.is_object() && !message.value("type", std::string()).empty())
                        {
                            if (message.value("type", std::string()) == "ping")
                            {
                                std::lock_guard<std::mutex> lock(this->companionSendMutex);
                                SendWebSocketFrame(client, 0x1, SafeJsonDump(nlohmann::json{ { "type", "pong" } }));
                            }
                            else
                            {
                                this->TryQueueCompanionMessage(message);
                            }
                        }
                    }
                    catch (...)
                    {
                    }
                }
            }
        }
        // 一覧からの除去はclientGuardが行う
    }
    else
    {
        SendAll(client, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    }
    }
    catch (const std::exception& e)
    {
        LogCaughtException(this->m_pApp, L"HandleCompanionClient", e);
    }
    catch (...)
    {
        LogCaughtUnknownException(this->m_pApp, L"HandleCompanionClient");
    }
    // ソケット後始末はclientGuardが行う
}

void CDataBroadcastingWV2::CompanionLoop(int port, std::string bindAddress, std::string token)
{
    WSADATA wsa = {};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
    {
        this->companionRunning = false;
        return;
    }
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET)
    {
        WSACleanup();
        this->companionRunning = false;
        return;
    }
    sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_port = htons((u_short)port);
    if (InetPtonA(AF_INET, bindAddress.c_str(), &address.sin_addr) != 1)
    {
        closesocket(listener);
        WSACleanup();
        this->companionRunning = false;
        return;
    }
    BOOL reuse = TRUE;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));
    if (bind(listener, (sockaddr*)&address, sizeof(address)) != 0 || listen(listener, 16) != 0)
    {
        this->m_pApp->AddLog(L"外部端末連携の待ち受けを開始できませんでした。", TVTest::LOG_TYPE_ERROR);
        closesocket(listener);
        WSACleanup();
        this->companionRunning = false;
        return;
    }
    this->companionListenSocket = listener;
    while (this->companionRunning)
    {
        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(listener, &readSet);
        timeval timeout = { 0, 500000 };
        if (select(0, &readSet, nullptr, nullptr, &timeout) <= 0)
        {
            continue;
        }
        SOCKET client = accept(listener, nullptr, nullptr);
        if (client == INVALID_SOCKET)
        {
            continue;
        }
        DWORD receiveTimeout = 5000;
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, (const char*)&receiveTimeout, sizeof(receiveTimeout));
        try
        {
            std::lock_guard<std::mutex> lock(this->companionClientsMutex);
            this->companionClientThreads.emplace_back([this, client, token]() {
                this->HandleCompanionClient(client, token);
            });
        }
        catch (const std::exception& e)
        {
            LogCaughtException(this->m_pApp, L"CompanionLoop/ClientThread", e);
            closesocket(client);
        }
        catch (...)
        {
            LogCaughtUnknownException(this->m_pApp, L"CompanionLoop/ClientThread");
            closesocket(client);
        }
    }
    closesocket(listener);
    this->companionListenSocket = INVALID_SOCKET;
    WSACleanup();
}

void CDataBroadcastingWV2::CompanionDiscoveryLoop(int port, std::string advertiseAddress)
{
    WSADATA wsa = {};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
    {
        return;
    }
    SOCKET socketHandle = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (socketHandle == INVALID_SOCKET)
    {
        WSACleanup();
        return;
    }
    BOOL reuse = TRUE;
    setsockopt(socketHandle, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));
    sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_port = htons(1900);
    address.sin_addr.s_addr = INADDR_ANY;
    if (bind(socketHandle, (sockaddr*)&address, sizeof(address)) == 0)
    {
        ip_mreq request = {};
        InetPtonA(AF_INET, "239.255.255.250", &request.imr_multiaddr);
        request.imr_interface.s_addr = INADDR_ANY;
        setsockopt(socketHandle, IPPROTO_IP, IP_ADD_MEMBERSHIP, (const char*)&request, sizeof(request));
        char buffer[4096];
        while (this->companionRunning)
        {
            fd_set readSet;
            FD_ZERO(&readSet);
            FD_SET(socketHandle, &readSet);
            timeval timeout = { 0, 500000 };
            if (select(0, &readSet, nullptr, nullptr, &timeout) <= 0)
            {
                continue;
            }
            sockaddr_in sender = {};
            int senderSize = sizeof(sender);
            int received = recvfrom(socketHandle, buffer, sizeof(buffer) - 1, 0, (sockaddr*)&sender, &senderSize);
            if (received <= 0)
            {
                continue;
            }
            buffer[received] = 0;
            std::string text = LowerAscii(buffer);
            if (text.find("m-search") == std::string::npos
                || (text.find("dial") == std::string::npos && text.find("ssdp:all") == std::string::npos))
            {
                continue;
            }
            std::string udn;
            RunGuarded(this->m_pApp, L"CompanionDiscoveryLoop/Udn", [this, &udn]() {
                udn = this->GetOrCreateCompanionUdn();
            });
            if (udn.empty())
            {
                continue;
            }
            std::string usn = "uuid:" + udn
                + "::urn:dial-multiscreen-org:service:dial:1";
            std::string location = "http://" + advertiseAddress + ":" + std::to_string(port)
                + "/companion/description.xml";
            std::string response = "HTTP/1.1 200 OK\r\n"
                "CACHE-CONTROL: max-age=1800\r\n"
                "EXT:\r\n"
                "LOCATION: " + location + "\r\n"
                "SERVER: TVTDataBroadcastingHybrid/1.0 UPnP/1.1\r\n"
                "ST: urn:dial-multiscreen-org:service:dial:1\r\n"
                "USN: " + usn + "\r\n\r\n";
            sendto(socketHandle, response.data(), (int)response.size(), 0, (sockaddr*)&sender, senderSize);
            // NOTIFY (ssdp:alive) もマルチキャストへ送る
            sockaddr_in multicast = {};
            multicast.sin_family = AF_INET;
            multicast.sin_port = htons(1900);
            InetPtonA(AF_INET, "239.255.255.250", &multicast.sin_addr);
            std::string notify = "NOTIFY * HTTP/1.1\r\n"
                "HOST: 239.255.255.250:1900\r\n"
                "CACHE-CONTROL: max-age=1800\r\n"
                "LOCATION: " + location + "\r\n"
                "NT: urn:dial-multiscreen-org:service:dial:1\r\n"
                "NTS: ssdp:alive\r\n"
                "SERVER: TVTDataBroadcastingHybrid/1.0 UPnP/1.1\r\n"
                "USN: " + usn + "\r\n\r\n";
            sendto(socketHandle, notify.data(), (int)notify.size(), 0,
                (sockaddr*)&multicast, sizeof(multicast));
        }
    }
    closesocket(socketHandle);
    WSACleanup();
}

void CDataBroadcastingWV2::StartCompanion()
{
    int port = this->GetIniItem(L"CompanionPort", 0);
    if (port <= 0 || port > 65535 || this->companionRunning)
    {
        return;
    }
    auto bindAddress = wstrToUTF8String(TrimWideSetting(this->GetIniItem(L"CompanionBindAddress", L"127.0.0.1")).c_str());
    if (bindAddress == "localhost")
    {
        bindAddress = "127.0.0.1";
    }
    auto token = wstrToUTF8String(TrimWideSetting(this->GetIniItem(L"CompanionToken", L"")).c_str());
    if (bindAddress.find(':') != std::string::npos)
    {
        // IPv6待ち受けは未対応。無言で失敗させず明示する
        this->m_pApp->AddLog(L"外部端末連携のIPv6アドレス指定は未対応です。IPv4アドレスを指定してください。", TVTest::LOG_TYPE_ERROR);
        return;
    }
    bool loopback = IsCompanionLoopbackAddress(bindAddress);
    if (!loopback && token.empty())
    {
        this->m_pApp->AddLog(L"外部端末連携は、ループバック以外で待ち受ける場合にCompanionTokenの設定が必要です。", TVTest::LOG_TYPE_ERROR);
        return;
    }
    this->companionRunning = true;
    try
    {
    this->companionThread = std::thread([this, port, bindAddress, token]() {
        this->CompanionLoop(port, bindAddress, token);
    });
    if (BroadcastSettings::ParseBroadcastBool(this->GetIniItem(L"CompanionDiscovery", L"0"), false))
    {
        auto advertise = this->ResolveCompanionAdvertiseAddress(bindAddress,
            wstrToUTF8String(TrimWideSetting(this->GetIniItem(L"CompanionAdvertiseAddress", L"")).c_str()));
        this->companionDiscoveryThread = std::thread([this, port, advertise]() {
            this->CompanionDiscoveryLoop(port, advertise);
        });
    }
    }
    catch (const std::exception& e)
    {
        LogCaughtException(this->m_pApp, L"StartCompanion", e);
        this->companionRunning = false;
        if (this->companionThread.joinable())
        {
            this->companionThread.join();
        }
        if (this->companionDiscoveryThread.joinable())
        {
            this->companionDiscoveryThread.join();
        }
    }
    catch (...)
    {
        LogCaughtUnknownException(this->m_pApp, L"StartCompanion");
        this->companionRunning = false;
        if (this->companionThread.joinable())
        {
            this->companionThread.join();
        }
        if (this->companionDiscoveryThread.joinable())
        {
            this->companionDiscoveryThread.join();
        }
    }
}
void CDataBroadcastingWV2::StopCompanion()
{
    // 再呼び出しでも後始末が進むよう、running=falseでも早期returnしない。
    // 各段階を分離し、join失敗等で後段を飛ばさない。
    this->companionRunning = false;
    RunGuarded(this->m_pApp, L"StopCompanion/JoinThread", [this]() {
        if (this->companionThread.joinable())
        {
            this->companionThread.join();
        }
    });
    RunGuarded(this->m_pApp, L"StopCompanion/JoinDiscoveryThread", [this]() {
        if (this->companionDiscoveryThread.joinable())
        {
            this->companionDiscoveryThread.join();
        }
    });
    std::vector<SOCKET> clients;
    RunGuarded(this->m_pApp, L"StopCompanion/SnapshotClients", [this, &clients]() {
        std::lock_guard<std::mutex> lock(this->companionClientsMutex);
        clients = this->companionClients;
    });
    for (auto client : clients)
    {
        shutdown(client, SD_BOTH);
    }
    std::vector<std::thread> threads;
    RunGuarded(this->m_pApp, L"StopCompanion/SwapClientThreads", [this, &threads]() {
        std::lock_guard<std::mutex> lock(this->companionClientsMutex);
        threads.swap(this->companionClientThreads);
    });
    for (auto&& thread : threads)
    {
        RunGuarded(this->m_pApp, L"StopCompanion/JoinClientThread", [&thread]() {
            if (thread.joinable())
            {
                thread.join();
            }
        });
    }
    RunGuarded(this->m_pApp, L"StopCompanion/ClearClients", [this]() {
        std::lock_guard<std::mutex> lock(this->companionClientsMutex);
        this->companionClients.clear();
    });
}
