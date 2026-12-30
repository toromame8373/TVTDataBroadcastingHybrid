#include "pch.h"
#include "proxy.h"

// 放送系IP通信 (BML双方向通信・XML-AITプル取得) の既定ヘッダ
// 実機形式に寄せた汎用表記で、特定のメーカー名・機種名は含めない。
// ini由来の値がHtml5Engine.inlからProxySessionへ設定された場合はそちらを使う。
namespace
{
    const wchar_t* const kDefaultBmlUserAgent =
        L"Mozilla/5.0 (compatible; DataBroadcastBrowser/1.0 (000000;TVTest;0001;0001); CC/JPN)";
    const wchar_t* const kDefaultAitUserAgent =
        L"Mozilla/5.0 (Linux; Hybridcast/1.0 (HD,4K;000000;TVTest;1.0;0001;); "
        L"DataBroadcastBrowser/1.0 (000000;TVTest;0001;0001); CC/JPN)";
    const wchar_t* const kDefaultBmlAccept =
        L"text/X-arib-bml, text/X-arib-css, text/X-arib-ecmascript, "
        L"image/jpeg, image/png, image/gif, text/html, */*;q=0.1";
    const wchar_t* const kDefaultAitAccept =
        L"application/xml, text/xml, */*;q=0.1";

    // ヘッダ値として安全な形に整える (前後空白の除去とCR/LFの除去)
    std::wstring SanitizeHeaderValue(std::wstring value)
    {
        std::wstring result;
        result.reserve(value.size());
        for (auto c : value)
        {
            if (c != L'\r' && c != L'\n')
            {
                result += c;
            }
        }
        return BroadcastSettings::TrimBroadcastSetting(std::move(result));
    }

    std::wstring LowerAsciiWide(std::wstring value)
    {
        for (auto&& c : value)
        {
            if (c >= L'A' && c <= L'Z')
            {
                c = (wchar_t)(c - L'A' + L'a');
            }
        }
        return value;
    }

    // XML-AITプル取得らしいURLかどうか (パス部分のみで判定する)
    bool IsAitUrl(const std::wstring& url)
    {
        auto path = LowerAsciiWide(url);
        auto schemeEnd = path.find(L"://");
        if (schemeEnd != std::wstring::npos)
        {
            auto pathStart = path.find(L'/', schemeEnd + 3);
            path = pathStart == std::wstring::npos ? std::wstring() : path.substr(pathStart);
        }
        auto query = path.find_first_of(L"?#");
        if (query != std::wstring::npos)
        {
            path.resize(query);
        }
        auto endsWith = [&path](const wchar_t* suffix) {
            auto length = wcslen(suffix);
            return path.size() >= length && path.compare(path.size() - length, length, suffix) == 0;
        };
        return endsWith(L".xml") || endsWith(L".ait")
            || path.find(L"/ait") != std::wstring::npos
            || path.find(L"ait_") != std::wstring::npos
            || path.find(L"_ait") != std::wstring::npos
            || path.find(L"ait-") != std::wstring::npos;
    }

    bool HasHeader(const std::vector<std::pair<LPCWSTR, LPCWSTR>>& headers, LPCWSTR name)
    {
        for (auto&& header : headers)
        {
            if (header.first && _wcsicmp(header.first, name) == 0)
            {
                return true;
            }
        }
        return false;
    }
}

ProxyRequest::ProxyRequest
(
    HINTERNET connect,
    HINTERNET request,
    std::function<void(DWORD)> errorCallback,
    std::function<void(DWORD statusCode, LPCWSTR statusCodeText, LPCWSTR headers, size_t contentLength, BYTE* content)> callback,
    std::vector<BYTE> payload
) : connect(connect), request(request), errorCallback(std::move(errorCallback)), callback(std::move(callback)), payload(std::move(payload))
{

}

void CALLBACK ProxyRequest::StaticAsyncCallback(HINTERNET hInternet, DWORD_PTR dwContext, DWORD dwInternetStatus, LPVOID lpvStatusInformation, DWORD dwStatusInformationLength)
{
    auto self = (ProxyRequest*)dwContext;
    if (self)
    {
        self->AsyncCallback(hInternet, dwInternetStatus, lpvStatusInformation, dwStatusInformationLength);
    }
}

void ProxyRequest::Fail(DWORD error)
{
    if (this->completed)
    {
        return;
    }
    if (!error)
    {
        error = GetLastError();
    }
    auto callback = std::exchange(errorCallback, nullptr);
    if (callback)
    {
        callback(error);
    }
    Close();
}

void ProxyRequest::AsyncCallback(HINTERNET hInternet, DWORD dwInternetStatus, LPVOID lpvStatusInformation, DWORD dwStatusInformationLength)
{
    switch (dwInternetStatus)
    {
    case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
    {
        if (!WinHttpReceiveResponse(hInternet, nullptr))
        {
            Fail();
            return;
        }
        break;
    }
    case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
    {
        if (!WinHttpQueryDataAvailable(hInternet, nullptr))
        {
            Fail();
            return;
        }
        break;
    }
    case WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE:
    {
        if (!lpvStatusInformation)
        {
            Fail();
            return;
        }
        auto const size = *(DWORD*)lpvStatusInformation;
        if (size == 0)
        {
            DWORD statusCode = 0, statusCodeSize = sizeof(statusCode);
            if (!WinHttpQueryHeaders(hInternet, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &statusCode, &statusCodeSize, nullptr))
            {
                Fail();
                return;
            }
            DWORD statusTextSize;
            std::unique_ptr<WCHAR[]> statusText;
            if (!WinHttpQueryHeaders(hInternet, WINHTTP_QUERY_STATUS_TEXT, nullptr, WINHTTP_NO_OUTPUT_BUFFER, &statusTextSize, nullptr) && GetLastError() == ERROR_INSUFFICIENT_BUFFER)
            {
                statusText = std::unique_ptr<WCHAR[]>(new WCHAR[statusTextSize / sizeof(WCHAR)]);
                if (!WinHttpQueryHeaders(hInternet, WINHTTP_QUERY_STATUS_TEXT, nullptr, statusText.get(), &statusTextSize, nullptr))
                {
                    Fail();
                    return;
                }
            }
            DWORD headersSize;
            std::unique_ptr<WCHAR[]> headers;
            if (!WinHttpQueryHeaders(hInternet, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, WINHTTP_NO_OUTPUT_BUFFER, &headersSize, WINHTTP_NO_HEADER_INDEX) && GetLastError() == ERROR_INSUFFICIENT_BUFFER)
            {
                headers = std::unique_ptr<WCHAR[]>(new WCHAR[headersSize / sizeof(WCHAR)]);
                if (!WinHttpQueryHeaders(hInternet, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, headers.get(), &headersSize, WINHTTP_NO_HEADER_INDEX))
                {
                    Fail();
                    return;
                }
            }
            if (callback)
            {
                // 呼び出し側がstd::wstring化するため、nullptrは渡さない
                callback(statusCode, statusText ? statusText.get() : L"", headers ? headers.get() : L"", data.size(), data.data());
            }
            Close();
            break;
        }
        auto prevSize = data.size();
        data.resize(prevSize + size);
        if (!WinHttpReadData(hInternet, data.data() + prevSize, size, nullptr))
        {
            Fail();
            return;
        }
        break;
    }
    case WINHTTP_CALLBACK_FLAG_READ_COMPLETE:
    {
        if (!WinHttpQueryDataAvailable(hInternet, nullptr))
        {
            Fail();
            return;
        }
        break;
    }
    case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR:
    {
        DWORD error = 0;
        if (lpvStatusInformation && dwStatusInformationLength >= sizeof(WINHTTP_ASYNC_RESULT))
        {
            error = ((WINHTTP_ASYNC_RESULT*)lpvStatusInformation)->dwError;
        }
        Fail(error);
        break;
    }
    }
}

void ProxyRequest::Close()
{
    if (this->completed)
    {
        return;
    }
    this->completed = true;
    delete this;
}

bool ProxyRequest::RequestAsync
(
    ProxySession& session,
    LPCWSTR url,
    LPCWSTR verb,
    std::vector<BYTE> payload,
    std::vector<std::pair<LPCWSTR, LPCWSTR>>& headers,
    std::function<void(DWORD)> errorCallback,
    std::function<void(DWORD statusCode, LPCWSTR statusCodeText, LPCWSTR headers, size_t contentLength, BYTE* content)> callback,
    DWORD* startError,
    const wchar_t** startStage
)
{
    auto attempt = [&](HINTERNET sessionHandle, std::vector<BYTE> attemptPayload,
        std::function<void(DWORD)> attemptErrorCallback,
        std::function<void(DWORD, LPCWSTR, LPCWSTR, size_t, BYTE*)> attemptCallback,
        DWORD* attemptError, const wchar_t** attemptStage) -> bool
    {
    auto fail = [attemptError, attemptStage](const wchar_t* stage) {
        if (attemptError) { *attemptError = GetLastError(); }
        if (attemptStage) { *attemptStage = stage; }
        return false;
    };
    if (!url || !verb || !sessionHandle)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return fail(L"arguments");
    }
    URL_COMPONENTSW components = { sizeof(URL_COMPONENTSW) };
    components.dwHostNameLength = 1;
    components.dwUrlPathLength = 1;
    components.dwExtraInfoLength = 1;
    if (!WinHttpCrackUrl(url, 0, 0, &components))
    {
        return fail(L"crack-url");
    }
    std::wstring hostName(components.lpszHostName, components.lpszHostName + components.dwHostNameLength);
    std::wstring urlPath(components.lpszUrlPath, components.lpszUrlPath + components.dwUrlPathLength);
    if (urlPath.empty())
    {
        urlPath = L"/";
    }
    // クエリ文字列 (?以降) も送る。フラグメントはExtraInfoに含まれても送らない
    if (components.dwExtraInfoLength > 0 && components.lpszExtraInfo && components.lpszExtraInfo[0] == L'?')
    {
        auto extraInfo = std::wstring(components.lpszExtraInfo, components.lpszExtraInfo + components.dwExtraInfoLength);
        auto fragment = extraInfo.find(L'#');
        if (fragment != std::wstring::npos)
        {
            extraInfo.resize(fragment);
        }
        urlPath += extraInfo;
    }
    auto connect = WinHttpConnect(sessionHandle, hostName.c_str(), components.nPort, 0);
    if (!connect)
    {
        return fail(L"connect-handle");
    }
    LPCWSTR acceptTypes[] = { L"*/*", nullptr };
    bool https = components.nScheme == INTERNET_SCHEME_HTTPS;
    auto request = WinHttpOpenRequest(connect, verb, urlPath.c_str(), nullptr, WINHTTP_NO_REFERER, acceptTypes, https ? WINHTTP_FLAG_SECURE : 0);
    if (!request)
    {
        auto error = GetLastError();
        WinHttpCloseHandle(connect);
        SetLastError(error);
        return fail(L"open-request");
    }
    std::unique_ptr<ProxyRequest> preq(new ProxyRequest(connect, request, std::move(attemptErrorCallback), std::move(attemptCallback), std::move(attemptPayload)));
    // 証明書検証は既定で有効。iniで明示的に許可された場合
    // (ProxyIgnoreCertificateErrors=1) のみ検証を無効化する
    if (https && session.GetIgnoreCertificateErrors())
    {
        DWORD securityFlags = SECURITY_FLAG_IGNORE_ALL_CERT_ERRORS;
        if (!WinHttpSetOption(request, WINHTTP_OPTION_SECURITY_FLAGS, &securityFlags, sizeof(securityFlags)))
        {
            return fail(L"security-flags");
        }
    }
    if (WinHttpSetStatusCallback(request, StaticAsyncCallback, WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS, 0) == WINHTTP_INVALID_STATUS_CALLBACK)
    {
        return fail(L"status-callback");
    }
    // ヘッダ追加は失敗してもリクエスト全体を落とさない。
    // 最初の失敗を警告として呼び出し側へ返し (attemptError/attemptStage)、
    // そのヘッダだけ飛ばして送信を続ける。
    auto addHeader = [&](const std::wstring& headerLine, const wchar_t* stage) {
        // ADD|REPLACE: 既存なら置き換え、無ければ追加する。
        // REPLACE単独だと、まだ存在しないヘッダ (User-Agent等。
        // WinHttpOpenでUA未指定のため既定では付かない) に対して
        // ERROR_WINHTTP_HEADER_NOT_FOUND (12150) で失敗する。
        if (!WinHttpAddRequestHeaders(request, headerLine.data(), (DWORD)headerLine.size(),
            WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE))
        {
            if (attemptError && *attemptError == 0)
            {
                *attemptError = GetLastError();
            }
            if (attemptStage && (*attemptStage == nullptr || (*attemptStage)[0] == L'\0'))
            {
                *attemptStage = stage;
            }
        }
    };
    // BML双方向通信・XML-AITプル取得向けにUser-AgentとAcceptを付ける。
    // 呼び出し側が指定済みの場合はそちらを優先する。
    // AcceptはWinHttpOpenRequestが付けた*/*を置き換える
    {
        auto broadcastHeaders = session.GetBroadcastHeadersForUrl(url);
        if (!HasHeader(headers, L"User-Agent") && !broadcastHeaders.first.empty())
        {
            addHeader(L"User-Agent: " + broadcastHeaders.first, L"add-broadcast-header");
        }
        if (!HasHeader(headers, L"Accept") && !broadcastHeaders.second.empty())
        {
            addHeader(L"Accept: " + broadcastHeaders.second, L"add-broadcast-header");
        }
    }
    for (auto&& header : headers)
    {
        if (!header.first || !header.second || !header.second[0])
        {
            continue;
        }
        auto headerLine = std::wstring(header.first) + L": " + header.second;
        // CRLFが含まれている不正なヘッダを除外
        // CRLFの直後に空白かタブがあればヘッダの区切りではなくトークンの区切りとして扱われるためこの処理は正しくない
        // ただし含めたリクエストを送る処理はないしfetchに含めることもできないし問題ない
        if (headerLine.find(L'\r') != std::wstring::npos || headerLine.find(L'\n') != std::wstring::npos)
        {
            continue;
        }
        addHeader(headerLine, L"add-header");
    }
    auto payloadSize = preq->payload.size();
    if (payloadSize > std::numeric_limits<DWORD>::max())
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return fail(L"payload-size");
    }
    // The whole payload is already buffered, so pass its real total
    // length and let WinHTTP emit Content-Length itself. The previous
    // WINHTTP_IGNORE_REQUEST_TOTAL_LENGTH switched the request to
    // chunked transfer encoding while a manual Content-Length header
    // was also present; that combination makes WinHttpSendRequest
    // fail synchronously for POSTs with a body (e.g. beacons).
    if (!WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
        payloadSize == 0 ? WINHTTP_NO_REQUEST_DATA : preq->payload.data(),
        (DWORD)payloadSize, (DWORD)payloadSize, (DWORD_PTR)preq.get()))
    {
        return fail(L"send-request");
    }
    // AsyncCallback中でdelete thisされる
    preq.release();
    return true;
    };
    DWORD firstError = 0;
    const wchar_t* firstStage = L"";
    if (attempt(session.GetSession(), payload, errorCallback, callback, &firstError, &firstStage))
    {
        // 成功時でもヘッダ追加失敗等の警告があれば呼び出し側へ返す
        if (startError) { *startError = firstError; }
        if (startStage) { *startStage = firstStage; }
        return true;
    }
    // Retry once without proxy autodetection. On tethering and other
    // networks without a WPAD proxy, AUTOMATIC_PROXY can fail the send
    // synchronously (ERROR_WINHTTP_AUTODETECTION_FAILED etc.) while a
    // direct connection works fine.
    auto direct = session.GetDirectSession();
    if (direct && direct != session.GetSession())
    {
        DWORD retryError = 0;
        const wchar_t* retryStage = L"";
        if (attempt(direct, std::move(payload), std::move(errorCallback), std::move(callback), &retryError, &retryStage))
        {
            if (startError) { *startError = firstError; }
            if (startStage) { *startStage = L"proxy-autodetect-fallback-direct"; }
            return true;
        }
        if (startError) { *startError = retryError; }
        if (startStage) { *startStage = retryStage; }
        return false;
    }
    if (startError) { *startError = firstError; }
    if (startStage) { *startStage = firstStage; }
    return false;
}

ProxyRequest::~ProxyRequest()
{
    if (request)
    {
        WinHttpCloseHandle(request);
    }
    if (connect)
    {
        WinHttpCloseHandle(connect);
    }
}

ProxySession::ProxySession()
{
    this->session = WinHttpOpen(nullptr, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC);
    this->directSession = WinHttpOpen(nullptr, WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC);
    // Tethering links can be slow to resolve/connect; give the phases
    // explicit, generous timeouts instead of the defaults.
    for (auto handle : { this->session, this->directSession })
    {
        if (handle)
        {
            WinHttpSetTimeouts(handle, 10000, 15000, 30000, 30000);
        }
    }
}

ProxySession::~ProxySession()
{
    if (this->directSession)
    {
        WinHttpCloseHandle(this->directSession);
    }
    if (this->session)
    {
        WinHttpCloseHandle(this->session);
    }
}

HINTERNET ProxySession::GetSession()
{
    return this->session;
}

HINTERNET ProxySession::GetDirectSession()
{
    return this->directSession;
}

void ProxySession::SetIgnoreCertificateErrors(bool ignore)
{
    this->ignoreCertificateErrors = ignore;
}

bool ProxySession::GetIgnoreCertificateErrors() const
{
    return this->ignoreCertificateErrors;
}

void ProxySession::SetBroadcastHeaders(std::wstring bmlUserAgent, std::wstring aitUserAgent, std::wstring bmlAccept, std::wstring aitAccept)
{
    std::lock_guard<std::mutex> lock(this->broadcastHeadersMutex);
    this->bmlUserAgent = SanitizeHeaderValue(std::move(bmlUserAgent));
    this->aitUserAgent = SanitizeHeaderValue(std::move(aitUserAgent));
    this->bmlAccept = SanitizeHeaderValue(std::move(bmlAccept));
    this->aitAccept = SanitizeHeaderValue(std::move(aitAccept));
}

std::pair<std::wstring, std::wstring> ProxySession::GetBroadcastHeadersForUrl(const std::wstring& url) const
{
    std::lock_guard<std::mutex> lock(this->broadcastHeadersMutex);
    if (IsAitUrl(url))
    {
        return {
            this->aitUserAgent.empty() ? std::wstring(kDefaultAitUserAgent) : this->aitUserAgent,
            this->aitAccept.empty() ? std::wstring(kDefaultAitAccept) : this->aitAccept,
        };
    }
    return {
        this->bmlUserAgent.empty() ? std::wstring(kDefaultBmlUserAgent) : this->bmlUserAgent,
        this->bmlAccept.empty() ? std::wstring(kDefaultBmlAccept) : this->bmlAccept,
    };
}
