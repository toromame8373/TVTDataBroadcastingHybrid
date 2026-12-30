#pragma once
#include <winhttp.h>
#include <atomic>
#include <cwchar>
#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

// Shared ini-value normalization helpers.
// Kept in this header because it is included before the main plugin source,
// so both the main source and Html5Engine.inl can use the same rules.
namespace BroadcastSettings
{
    // Trim leading/trailing ASCII whitespace (space, tab, CR, LF).
    inline std::wstring TrimBroadcastSetting(std::wstring value)
    {
        auto first = value.find_first_not_of(L" \t\r\n");
        if (first == std::wstring::npos)
        {
            return {};
        }
        auto last = value.find_last_not_of(L" \t\r\n");
        return value.substr(first, last - first + 1);
    }

    // Trim, then lower-case ASCII letters. Used for keyword-style settings
    // so that e.g. " Shared ", "SHARED" and "shared" compare equal.
    inline std::wstring NormalizeBroadcastSetting(std::wstring value)
    {
        value = TrimBroadcastSetting(std::move(value));
        for (auto&& c : value)
        {
            if (c >= L'A' && c <= L'Z')
            {
                c = (wchar_t)(c - L'A' + L'a');
            }
        }
        return value;
    }

    // FontAssignmentMode: "split" (default, separate typefaces),
    // "shared" (one typeface for everything) and "pair" (gothic separate,
    // round and bold-round share the round typeface). Trimmed and
    // case-insensitive; unknown values fall back to "split". This matches
    // the trim + lower-case rule used on the TypeScript side.
    inline std::wstring NormalizeFontAssignmentMode(const std::wstring& value)
    {
        auto normalized = NormalizeBroadcastSetting(value);
        if (normalized == L"shared" || normalized == L"pair")
        {
            return normalized;
        }
        return L"split";
    }

    // Kept for compatibility with existing callers: true only for "shared".
    inline bool IsSharedFontAssignmentMode(const std::wstring& value)
    {
        return NormalizeFontAssignmentMode(value) == L"shared";
    }

    // Boolean ini values: 1/true/yes/on and 0/false/no/off (trimmed,
    // case-insensitive). Other integer values follow the old
    // GetPrivateProfileInt behaviour (non-zero is true).
    // Empty or unrecognized values return the default.
    inline bool ParseBroadcastBool(const std::wstring& value, bool defaultValue)
    {
        auto normalized = NormalizeBroadcastSetting(value);
        if (normalized.empty())
        {
            return defaultValue;
        }
        if (normalized == L"1" || normalized == L"true" || normalized == L"yes" || normalized == L"on")
        {
            return true;
        }
        if (normalized == L"0" || normalized == L"false" || normalized == L"no" || normalized == L"off")
        {
            return false;
        }
        wchar_t* end = nullptr;
        long parsed = wcstol(normalized.c_str(), &end, 0);
        if (end != normalized.c_str() && end != nullptr && *end == L'\0')
        {
            return parsed != 0;
        }
        return defaultValue;
    }

    // CaptionLanguage: a language tag such as "ja" (default) or "en".
    // Trimmed and lower-cased; anything that is not a short
    // letters/digits/hyphen tag falls back to "ja".
    inline std::wstring NormalizeCaptionLanguage(const std::wstring& value)
    {
        auto normalized = NormalizeBroadcastSetting(value);
        if (normalized.empty() || normalized.size() > 16)
        {
            return L"ja";
        }
        for (auto c : normalized)
        {
            bool ok = (c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') || c == L'-';
            if (!ok)
            {
                return L"ja";
            }
        }
        return normalized;
    }

    // CaptionAudioMode: "main" (default), "sub" or "main-sub".
    // Trimmed and case-insensitive; unknown values fall back to "main".
    inline std::wstring NormalizeCaptionAudioMode(const std::wstring& value)
    {
        auto normalized = NormalizeBroadcastSetting(value);
        if (normalized == L"sub")
        {
            return L"sub";
        }
        if (normalized == L"main-sub" || normalized == L"main_sub" || normalized == L"both")
        {
            return L"main-sub";
        }
        return L"main";
    }

    // AccessibilityCaptionScale: percent, default 100, clamped to 50-200.
    // Non-numeric values fall back to 100.
    inline int ParseAccessibilityCaptionScale(const std::wstring& value)
    {
        auto normalized = TrimBroadcastSetting(value);
        wchar_t* end = nullptr;
        long parsed = wcstol(normalized.c_str(), &end, 10);
        if (end == normalized.c_str() || end == nullptr || *end != L'\0')
        {
            return 100;
        }
        if (parsed < 50)
        {
            return 50;
        }
        if (parsed > 200)
        {
            return 200;
        }
        return (int)parsed;
    }
}

class ProxySession
{
    HINTERNET session = nullptr;
    // Direct (no-proxy) fallback session. With AUTOMATIC_PROXY, a WPAD
    // autodetection failure (common on tethering / networks without a
    // proxy) makes WinHttpSendRequest fail synchronously even though a
    // direct connection would work, so requests retry on this session.
    HINTERNET directSession = nullptr;
    // Certificate verification is on by default. It is only disabled when
    // the user explicitly opts in (ProxyIgnoreCertificateErrors ini key,
    // applied from Html5Engine.inl via SetIgnoreCertificateErrors).
    std::atomic<bool> ignoreCertificateErrors{ false };
    // Broadcast root certificate verification (default on): when TLS
    // fails only because the issuer chain ends at the broadcast
    // private root (Cybertrust Japan Private Root, which Windows does
    // not trust), the server certificate chain is verified against
    // the officially published root/intermediate CA certificates
    // embedded in proxy.cpp, and the request is retried once with
    // SECURITY_FLAG_IGNORE_UNKNOWN_CA only (CN/date/revocation checks
    // stay on). ProxyBroadcastRootCert=0 disables this.
    std::atomic<bool> broadcastRootCert{ true };
    mutable std::mutex broadcastHeadersMutex;
    // Default User-Agent / Accept for broadcast IP requests made through
    // the proxy (BML bidirectional communication and XML-AIT retrieval).
    // An empty value means "use the built-in generic default" in proxy.cpp.
    std::wstring bmlUserAgent;
    std::wstring aitUserAgent;
    std::wstring bmlAccept;
    std::wstring aitAccept;
    // Diagnostic logger (Html5Debug only; the sink itself decides
    // whether anything is written). Set once at session creation.
    std::function<void(const std::wstring&)> diagLogger;
public:
    HINTERNET GetSession();
    HINTERNET GetDirectSession();
    ProxySession();
    ~ProxySession();
    ProxySession(const ProxySession&) = delete;
    ProxySession& operator=(const ProxySession&) = delete;

    void SetDiagLogger(std::function<void(const std::wstring&)> logger);
    std::function<void(const std::wstring&)> GetDiagLogger() const;

    void SetIgnoreCertificateErrors(bool ignore);
    bool GetIgnoreCertificateErrors() const;

    void SetBroadcastRootCert(bool enable);
    bool GetBroadcastRootCert() const;

    // Set the broadcast default headers. Values are trimmed and stripped
    // of CR/LF. Passing an empty string restores the built-in default.
    void SetBroadcastHeaders(std::wstring bmlUserAgent, std::wstring aitUserAgent, std::wstring bmlAccept, std::wstring aitAccept);
    // Pick the User-Agent / Accept pair for a request URL: XML-AIT
    // retrieval URLs get the AIT pair, everything else the BML pair.
    // The returned values are never empty.
    std::pair<std::wstring, std::wstring> GetBroadcastHeadersForUrl(const std::wstring& url) const;
};

class ProxyRequest
{
    HINTERNET connect = nullptr;
    HINTERNET request = nullptr;
    bool completed = false;
    // The whole response is buffered before the callback is invoked;
    // streaming is not needed here.
    std::vector<BYTE> data;
    std::function<void(DWORD)> errorCallback;
    std::function<void(DWORD statusCode, LPCWSTR statusCodeText, LPCWSTR headers, size_t contentLength, BYTE* content)> callback;
    std::vector<BYTE> payload;
    // Diagnostics: stage timing and TLS failure detail. Only used to
    // build a log line on failure; no certificate body or payload is
    // ever recorded, only metadata (issuer/subject/validity/thumbprint).
    std::function<void(const std::wstring&)> diagLogger;
    std::wstring diagHost;
    bool diagHttps = false;
    ULONGLONG diagStartTick = 0;
    const wchar_t* diagLastStage = L"created";
    ULONGLONG diagLastStageTick = 0;
    DWORD diagSecureFailureFlags = 0;
    bool diagFailureLogged = false;
    // Broadcast-root certificate retry context. Everything needed to
    // re-issue this request once after the server certificate chain
    // has been verified against the embedded broadcast root. Header
    // strings are owned copies (the caller's pointers may be gone by
    // the time the asynchronous TLS failure arrives).
    ProxySession* retrySession = nullptr;
    HINTERNET retrySessionHandle = nullptr;
    std::wstring retryUrl;
    std::wstring retryVerb;
    std::vector<std::pair<std::wstring, std::wstring>> retryHeaders;
    bool certRetryAllowed = false;
    void DiagStage(const wchar_t* stage);
    void LogFailureDetail(DWORD error, const wchar_t* stage);
    // On an INVALID_CA-only TLS failure, verify the server
    // certificate chain against the broadcast root and, if it
    // verifies, re-issue the request once. Returns true when the
    // retry was started (callbacks transferred to the new request).
    bool TryBroadcastRootRetry(DWORD error);
    static bool StartAttempt
    (
        ProxySession& session,
        HINTERNET sessionHandle,
        const std::wstring& url,
        const std::wstring& verb,
        std::vector<BYTE> payload,
        const std::vector<std::pair<std::wstring, std::wstring>>& headers,
        std::function<void(DWORD)> errorCallback,
        std::function<void(DWORD, LPCWSTR, LPCWSTR, size_t, BYTE*)> callback,
        DWORD* startError,
        const wchar_t** startStage,
        bool ignoreUnknownCa,
        bool allowCertRetry
    );
    ProxyRequest
    (
        HINTERNET connect,
        HINTERNET request,
        std::function<void(DWORD)> errorCallback,
        std::function<void(DWORD statusCode, LPCWSTR statusCodeText, LPCWSTR headers, size_t contentLength, BYTE* content)> callback,
        std::vector<BYTE> payload
    );
    static void CALLBACK StaticAsyncCallback(HINTERNET hInternet, DWORD_PTR dwContext, DWORD dwInternetStatus, LPVOID lpvStatusInformation, DWORD dwStatusInformationLength);
    void Fail(DWORD error = 0);
    void AsyncCallback(HINTERNET hInternet, DWORD dwInternetStatus, LPVOID lpvStatusInformation, DWORD dwStatusInformationLength);
    void Close();
public:
    // Asynchronous HTTP request. On completion the callback is invoked
    // on another thread. If the caller did not supply User-Agent / Accept
    // headers, broadcast defaults (see ProxySession) are added.
    // On a synchronous start failure, startError/startStage (when given)
    // receive the WinHTTP error code and the stage that failed, so the
    // caller can log why the request never started. On success they may
    // still carry a non-fatal warning (e.g. a header that could not be
    // added and was skipped, or the direct-connection fallback).
    static bool RequestAsync
    (
        ProxySession& session,
        LPCWSTR url,
        LPCWSTR verb,
        std::vector<BYTE> payload,
        std::vector<std::pair<LPCWSTR, LPCWSTR>>& headers,
        std::function<void(DWORD)> errorCallback,
        std::function<void(DWORD statusCode, LPCWSTR statusCodeText, LPCWSTR headers, size_t contentLength, BYTE* content)> callback,
        DWORD* startError = nullptr,
        const wchar_t** startStage = nullptr
    );
    ~ProxyRequest();
    ProxyRequest(const ProxyRequest&) = delete;
    ProxyRequest& operator=(const ProxyRequest&) = delete;
};
