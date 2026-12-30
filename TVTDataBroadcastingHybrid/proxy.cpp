#include "pch.h"
#include "proxy.h"
#include <wincrypt.h>

#pragma comment(lib, "crypt32.lib")

// WinHttpSetTimeouts values (resolve/connect/send/receive, ms).
// Logged on failure so a timeout can be told apart from a
// certificate error. Keep in sync with ProxySession's constructor.
namespace
{
    constexpr int kTimeoutResolveMs = 10000;
    constexpr int kTimeoutConnectMs = 15000;
    constexpr int kTimeoutSendMs = 30000;
    constexpr int kTimeoutReceiveMs = 30000;
}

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

    bool HasHeader(const std::vector<std::pair<std::wstring, std::wstring>>& headers, LPCWSTR name)
    {
        for (auto&& header : headers)
        {
            if (_wcsicmp(header.first.c_str(), name) == 0)
            {
                return true;
            }
        }
        return false;
    }

    std::wstring HexDword(DWORD value)
    {
        wchar_t buf[16];
        swprintf_s(buf, L"0x%08lx", (unsigned long)value);
        return buf;
    }

    // Decode WINHTTP_CALLBACK_STATUS_SECURE_FAILURE flags.
    std::wstring SecureFailureFlagNames(DWORD flags)
    {
        std::wstring names;
        auto add = [&names](const wchar_t* name) {
            if (!names.empty()) { names += L"|"; }
            names += name;
        };
        if (flags & WINHTTP_CALLBACK_STATUS_FLAG_CERT_REV_FAILED) { add(L"CERT_REV_FAILED"); }
        if (flags & WINHTTP_CALLBACK_STATUS_FLAG_INVALID_CERT) { add(L"INVALID_CERT"); }
        if (flags & WINHTTP_CALLBACK_STATUS_FLAG_CERT_REVOKED) { add(L"CERT_REVOKED"); }
        if (flags & WINHTTP_CALLBACK_STATUS_FLAG_INVALID_CA) { add(L"INVALID_CA"); }
        if (flags & WINHTTP_CALLBACK_STATUS_FLAG_CERT_CN_INVALID) { add(L"CERT_CN_INVALID"); }
        if (flags & WINHTTP_CALLBACK_STATUS_FLAG_CERT_DATE_INVALID) { add(L"CERT_DATE_INVALID"); }
        if (flags & WINHTTP_CALLBACK_STATUS_FLAG_CERT_WRONG_USAGE) { add(L"CERT_WRONG_USAGE"); }
        if (flags & WINHTTP_CALLBACK_STATUS_FLAG_SECURITY_CHANNEL_ERROR) { add(L"SECURITY_CHANNEL_ERROR"); }
        return names.empty() ? std::wstring(L"none") : names;
    }

    std::wstring FileTimeToIso(const FILETIME& ft)
    {
        SYSTEMTIME st = {};
        if (!FileTimeToSystemTime(&ft, &st))
        {
            return L"?";
        }
        wchar_t buf[32];
        swprintf_s(buf, L"%04d-%02d-%02dT%02d:%02d:%02dZ",
            st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        return buf;
    }

    // Certificate metadata only: subject/issuer simple names, validity
    // period and SHA-1 thumbprint. The certificate body is never logged.
    std::wstring CertMetadata(PCCERT_CONTEXT cert)
    {
        std::wstring result;
        wchar_t name[256];
        if (CertGetNameStringW(cert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, name, 256))
        {
            result += L" certSubject=\"";
            result += name;
            result += L"\"";
        }
        if (CertGetNameStringW(cert, CERT_NAME_SIMPLE_DISPLAY_TYPE, CERT_NAME_ISSUER_FLAG, nullptr, name, 256))
        {
            result += L" certIssuer=\"";
            result += name;
            result += L"\"";
        }
        if (cert->pCertInfo)
        {
            result += L" certNotBefore=" + FileTimeToIso(cert->pCertInfo->NotBefore);
            result += L" certNotAfter=" + FileTimeToIso(cert->pCertInfo->NotAfter);
        }
        BYTE hash[20];
        DWORD hashSize = sizeof(hash);
        if (CertGetCertificateContextProperty(cert, CERT_HASH_PROP_ID, hash, &hashSize))
        {
            result += L" certThumbprint=";
            for (DWORD i = 0; i < hashSize; i++)
            {
                wchar_t buf[4];
                swprintf_s(buf, L"%02x", hash[i]);
                result += buf;
            }
        }
        return result;
    }

    // Broadcast private root / intermediate CA certificates.
    // Source: Cybertrust's official repository page for
    // "Cybertrust Private SSL for SHA-1"
    // (https://www.cybertrust.ne.jp/pvt/), which publishes both
    // certificates as public downloads and states the root must be
    // registered in the client environment in advance. These are
    // public CA certificates (no private key material); embedding
    // them is the registration the page describes. Verified against
    // the CPS: root serial 01, 2015-04-02..2030-05-02, SHA-1
    // thumbprint 6f7009d4d0aad0a292322978f0c319de67f8faa8;
    // intermediate "Cybertrust Japan Private CA G1" serial 0e,
    // 2015-04-13..2030-05-02, SHA-1 thumbprint
    // eed4a1c690928b36574ce9f1cc6091422b1183d9.
    const char* const kBroadcastRootCertPem = R"PEM(-----BEGIN CERTIFICATE-----
MIIDcTCCAlmgAwIBAgIBATANBgkqhkiG9w0BAQUFADBaMQswCQYDVQQGEwJKUDEj
MCEGA1UEChMaQ3liZXJ0cnVzdCBKYXBhbiBDby4sIEx0ZC4xJjAkBgNVBAMTHUN5
YmVydHJ1c3QgSmFwYW4gUHJpdmF0ZSBSb290MB4XDTE1MDQwMjAyMDYwMVoXDTMw
MDUwMjAyMDEyOFowWjELMAkGA1UEBhMCSlAxIzAhBgNVBAoTGkN5YmVydHJ1c3Qg
SmFwYW4gQ28uLCBMdGQuMSYwJAYDVQQDEx1DeWJlcnRydXN0IEphcGFuIFByaXZh
dGUgUm9vdDCCASIwDQYJKoZIhvcNAQEBBQADggEPADCCAQoCggEBANRf6Zhwuw8J
QnciFiZrv9ku2+Hk+cP2i6ne9pUYcxpjHOrFpexutxCDY50KzVI2cl/02jQOIggy
fwHjb02HiKIfQQxVl4uvMTntsBSj6/jef3i0E3d2UIHIUdQNZVx0nlqmKQU3/iWZ
8jRe4ZwJIW9yqfyl9Pqv4uhIwVEe93PrVzEQ7ZOaMa35Y1DHhH7kqFMtQRWHDsZM
23F9Tpw2qCrEeLJLn2UomGov/QKbkkhpvveET1yr4LCQNnNzx2uQKpBIvBey5/sa
rMQOjTrVwdt0Km4xdlMCzdeaLevm27n4xQJwHVSzpqy0MtyI19KBhYvLzypZcaQA
n1fCz4VyBpMCAwEAAaNCMEAwDwYDVR0TAQH/BAUwAwEB/zAOBgNVHQ8BAf8EBAMC
AQYwHQYDVR0OBBYEFHZVtk5xhInK8MjezkA4xQk2K5vfMA0GCSqGSIb3DQEBBQUA
A4IBAQA13NgD4nF9v32Uyfdi9CQbWgaEFaWXU38EWL1E/JdlAqdriBZc7ss9/lWc
rH8Q9cF6UtPpv5cwcmpHDF3A4jN87K2vnPB56qior7fepe62SJRvYR83xaVZAc0j
zrYA3pu1uiSwZFPB6AjES/FrScFObB+XxTDrysJMI/M5RaauFISIOUeXRxHUgENB
nABfrmEFm/lnXbyokvekdT1EFUeOmn6Jk/fMsNOD6+LaD/oJzC4soQNNljaJVsc0
ZO4SlAPCtVvEXv56CB2H/oJ33/yJY76yfjrskS+qixWuf4HsR/ODI4um0a3lDVT6
OIZFDokTmtCoVtK3u1GunS9KXivP
-----END CERTIFICATE-----)PEM";
    const char* const kBroadcastIntermediateCertPem = R"PEM(-----BEGIN CERTIFICATE-----
MIIEOTCCAyGgAwIBAgIBDjANBgkqhkiG9w0BAQUFADBaMQswCQYDVQQGEwJKUDEj
MCEGA1UEChMaQ3liZXJ0cnVzdCBKYXBhbiBDby4sIEx0ZC4xJjAkBgNVBAMTHUN5
YmVydHJ1c3QgSmFwYW4gUHJpdmF0ZSBSb290MB4XDTE1MDQxMzA2MDcxM1oXDTMw
MDUwMjAyMDEyOFowWzELMAkGA1UEBhMCSlAxIzAhBgNVBAoTGkN5YmVydHJ1c3Qg
SmFwYW4gQ28uLCBMdGQuMScwJQYDVQQDEx5DeWJlcnRydXN0IEphcGFuIFByaXZh
dGUgQ0EgRzEwggEiMA0GCSqGSIb3DQEBAQUAA4IBDwAwggEKAoIBAQDcC1LVI4mJ
Z49H5YK7LEt/4vUZX+U3cXAE/1LUnSzyWoulBj0QDDdm9fD8gL5YGmKuj8nQFFLc
vrG51d4/yTDrU6sE4jpfbfMLejtLe83l+0ANQq7PCrmH30RLbhdELFwfXjlPe4N6
Tm2RPGPrwqm42aLgWKtOwS3JJhrns1/3X/gbLJ0PRD8oAH3tYmMUtWhyBCiFYNyH
4s3yKiUofvVo34POarI7wtmZJsmIXqbxtUGy0Dd7yzoToPYFHKRUwEXBm5atDMMR
XNZHYU4Ba/vpGO/HTrGyMMf8yAN0mZ+DxT8Y0uCj7S11rGmOEZYHQXeyez2S1IlN
JvRCBgEi+/HzAgMBAAGjggEHMIIBAzASBgNVHRMBAf8ECDAGAQH/AgEAMEcGA1Ud
IARAMD4wPAYJKoMIjJsRAgEBMC8wLQYIKwYBBQUHAgEWIWh0dHBzOi8vd3d3LmN5
YmVydHJ1c3QubmUuanAvcHZ0LzAOBgNVHQ8BAf8EBAMCAQYwHwYDVR0jBBgwFoAU
dlW2TnGEicrwyN7OQDjFCTYrm98wVAYDVR0fBE0wSzBJoEegRYZDaHR0cDovL3B2
dC5tYW5hZ2VkcGtpLm5lLmpwL21wa2kvQ3liZXJ0cnVzdEphcGFuUHJpdmF0ZVJv
b3QvY2RwLmNybDAdBgNVHQ4EFgQUqXLRWZBIL5ESedybGIKLSn8BALowDQYJKoZI
hvcNAQEFBQADggEBAFySHH1wDjkQ9rW0RXyApvasfeGv0goSzcmtOt+JQl/NI0zH
342Z1yZ+VrJI+5CvcjrYzU1f7xgpoCS6MWsejcd0J3Z2iZvaxZ7cRpg3Z6gwR0AF
JohNjcVOJlkAVY7aefLcuuzYB25kqFh25FxpFi16RXo1oXteuoJUWYC7Cv0x+RMd
W9b3wdrNYoyEReXx8VHQQ74XDkcGQRBtK346sledzpGJjEZl+ldwo2LadJJv6uwU
8hymKVl9bBmnpBmDNpB0ZL1ELRZNZj0vynruD8LF4lNmw95V7GhKWKPFSsax0vHh
+Wk09HpATWb1GVe2vBqbAxmUPdK4x5L86dSbKnQ=
-----END CERTIFICATE-----)PEM";
    // SHA-1 thumbprint of the root above; the built chain must end
    // at exactly this certificate.
    const BYTE kBroadcastRootThumbprint[20] = {
        0x6f, 0x70, 0x09, 0xd4, 0xd0, 0xaa, 0xd0, 0xa2, 0x92, 0x32,
        0x29, 0x78, 0xf0, 0xc3, 0x19, 0xde, 0x67, 0xf8, 0xfa, 0xa8
    };

    PCCERT_CONTEXT CertFromPem(const char* pem)
    {
        DWORD derSize = 0;
        if (!CryptStringToBinaryA(pem, 0, CRYPT_STRING_BASE64HEADER, nullptr, &derSize, nullptr, nullptr))
        {
            return nullptr;
        }
        std::vector<BYTE> der(derSize);
        if (!CryptStringToBinaryA(pem, 0, CRYPT_STRING_BASE64HEADER, der.data(), &derSize, nullptr, nullptr))
        {
            return nullptr;
        }
        return CertCreateCertificateContext(X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, der.data(), derSize);
    }

    bool HostMatchesDnsName(const std::wstring& host, const std::wstring& pattern)
    {
        auto h = LowerAsciiWide(host);
        auto p = LowerAsciiWide(pattern);
        if (p.rfind(L"*.", 0) == 0)
        {
            auto suffix = p.substr(1); // ".example.jp"
            if (h.size() <= suffix.size() || h.compare(h.size() - suffix.size(), suffix.size(), suffix) != 0)
            {
                return false;
            }
            // Wildcard covers exactly one label.
            return h.find(L'.') == h.size() - suffix.size();
        }
        return h == p;
    }

    // Hostname check against SAN dNSName entries, falling back to CN.
    bool CertMatchesHost(PCCERT_CONTEXT cert, const std::wstring& host)
    {
        if (cert->pCertInfo)
        {
            auto ext = CertFindExtension(szOID_SUBJECT_ALT_NAME2,
                cert->pCertInfo->cExtension, cert->pCertInfo->rgExtension);
            if (ext)
            {
                DWORD decodedSize = 0;
                if (CryptDecodeObjectEx(X509_ASN_ENCODING, X509_ALTERNATE_NAME,
                    ext->Value.pbData, ext->Value.cbData,
                    CRYPT_DECODE_ALLOC_FLAG, nullptr, nullptr, &decodedSize))
                {
                    std::vector<BYTE> buffer(decodedSize);
                    auto altNames = (CERT_ALT_NAME_INFO*)buffer.data();
                    if (CryptDecodeObjectEx(X509_ASN_ENCODING, X509_ALTERNATE_NAME,
                        ext->Value.pbData, ext->Value.cbData, 0, nullptr,
                        altNames, &decodedSize))
                    {
                        bool sawDns = false;
                        for (DWORD i = 0; i < altNames->cAltEntry; i++)
                        {
                            auto& entry = altNames->rgAltEntry[i];
                            if (entry.dwAltNameChoice == CERT_ALT_NAME_DNS_NAME && entry.pwszDNSName)
                            {
                                sawDns = true;
                                if (HostMatchesDnsName(host, entry.pwszDNSName))
                                {
                                    return true;
                                }
                            }
                        }
                        if (sawDns)
                        {
                            return false;
                        }
                    }
                }
            }
        }
        wchar_t cn[256];
        if (CertGetNameStringW(cert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, cn, 256))
        {
            return HostMatchesDnsName(host, cn);
        }
        return false;
    }

    // Verify a server certificate against the embedded broadcast
    // root: chain signatures and validity periods via the Windows
    // chain engine with the official root/intermediate as the only
    // additional store, chain must terminate at the pinned root
    // thumbprint, hostname must match, and EKU (when present) must
    // allow server authentication. Revocation is cache-only (no
    // network fetch); an unknown revocation status is tolerated and
    // reported in detail, as is the SHA-1 signature this CA uses by
    // design. Everything else (expired, bad signature, revoked,
    // wrong usage, partial chain) fails.
    bool VerifyAgainstBroadcastRoot(PCCERT_CONTEXT cert, const std::wstring& host, std::wstring& detail)
    {
        detail.clear();
        if (!cert)
        {
            detail = L"no-cert";
            return false;
        }
        if (!CertMatchesHost(cert, host))
        {
            detail = L"hostname-mismatch";
            return false;
        }
        // EKU: absent means unrestricted; present must include
        // serverAuth or anyExtendedKeyUsage.
        {
            DWORD usageSize = 0;
            if (CertGetEnhancedKeyUsage(cert, 0, nullptr, &usageSize) && usageSize > 0)
            {
                std::vector<BYTE> buffer(usageSize);
                auto usage = (CERT_ENHKEY_USAGE*)buffer.data();
                if (CertGetEnhancedKeyUsage(cert, 0, usage, &usageSize) && usage->cUsageIdentifier > 0)
                {
                    bool ok = false;
                    for (DWORD i = 0; i < usage->cUsageIdentifier; i++)
                    {
                        if (strcmp(usage->rgpszUsageIdentifier[i], szOID_PKIX_KP_SERVER_AUTH) == 0
                            || strcmp(usage->rgpszUsageIdentifier[i], szOID_ANY_ENHANCED_KEY_USAGE) == 0)
                        {
                            ok = true;
                        }
                    }
                    if (!ok)
                    {
                        detail = L"eku-not-server-auth";
                        return false;
                    }
                }
            }
        }
        HCERTSTORE store = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, nullptr);
        if (!store)
        {
            detail = L"store-open-failed";
            return false;
        }
        bool ok = false;
        PCCERT_CHAIN_CONTEXT chain = nullptr;
        do
        {
            for (auto pem : { kBroadcastRootCertPem, kBroadcastIntermediateCertPem })
            {
                auto caCert = CertFromPem(pem);
                if (!caCert)
                {
                    detail = L"embedded-cert-decode-failed";
                    break;
                }
                CertAddCertificateContextToStore(store, caCert, CERT_STORE_ADD_REPLACE_EXISTING, nullptr);
                CertFreeCertificateContext(caCert);
            }
            if (!detail.empty())
            {
                break;
            }
            CERT_CHAIN_PARA para = {};
            para.cbSize = sizeof(para);
            para.RequestedUsage.dwType = USAGE_MATCH_TYPE_AND;
            LPSTR usages[] = { (LPSTR)szOID_PKIX_KP_SERVER_AUTH };
            para.RequestedUsage.Usage.cUsageIdentifier = 1;
            para.RequestedUsage.Usage.rgpszUsageIdentifier = usages;
            if (!CertGetCertificateChain(nullptr, cert, nullptr, store, &para,
                CERT_CHAIN_REVOCATION_CHECK_CHAIN_EXCLUDE_ROOT | CERT_CHAIN_CACHE_ONLY_URL_RETRIEVAL,
                nullptr, &chain) || !chain || chain->cChain == 0)
            {
                detail = L"chain-build-failed error=" + std::to_wstring(GetLastError());
                break;
            }
            auto simple = chain->rgpChain[0];
            DWORD trust = chain->TrustStatus.dwErrorStatus;
            detail = L"chainLength=" + std::to_wstring(simple->cElement)
                + L" trustStatus=" + HexDword(trust);
            if (simple->cElement < 2)
            {
                detail += L" chain-too-short";
                break;
            }
            // Chain must terminate at the pinned broadcast root.
            auto rootElement = simple->rgpElement[simple->cElement - 1];
            BYTE hash[20];
            DWORD hashSize = sizeof(hash);
            if (!CertGetCertificateContextProperty(rootElement->pCertContext,
                CERT_HASH_PROP_ID, hash, &hashSize)
                || hashSize != sizeof(kBroadcastRootThumbprint)
                || memcmp(hash, kBroadcastRootThumbprint, sizeof(hash)) != 0)
            {
                detail += L" root-thumbprint-mismatch";
                break;
            }
            // Validity period of every element (leaf included).
            bool timeOk = true;
            for (DWORD i = 0; i < simple->cElement; i++)
            {
                if (CertVerifyTimeValidity(nullptr, simple->rgpElement[i]->pCertContext->pCertInfo) != 0)
                {
                    timeOk = false;
                }
            }
            if (!timeOk)
            {
                detail += L" not-time-valid";
                break;
            }
            DWORD allowed = CERT_TRUST_IS_UNTRUSTED_ROOT
                | CERT_TRUST_REVOCATION_STATUS_UNKNOWN
                | CERT_TRUST_IS_OFFLINE_REVOCATION;
#ifdef CERT_TRUST_HAS_WEAK_SIGNATURE
            allowed |= CERT_TRUST_HAS_WEAK_SIGNATURE;
#endif
            if (trust & ~allowed)
            {
                detail += L" trust-errors-present";
                break;
            }
            ok = true;
        } while (false);
        if (chain)
        {
            CertFreeCertificateChain(chain);
        }
        CertCloseStore(store, 0);
        return ok;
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

void ProxyRequest::DiagStage(const wchar_t* stage)
{
    this->diagLastStage = stage;
    this->diagLastStageTick = GetTickCount64();
}

// One diagnostic line per failed request (Html5Debug sink decides
// whether it is written). Distinguishes certificate verification
// failure (secureFailure flags / cert metadata) from a slow link
// (stage timings against the configured timeouts).
void ProxyRequest::LogFailureDetail(DWORD error, const wchar_t* stage)
{
    if (!this->diagLogger || this->diagFailureLogged)
    {
        return;
    }
    this->diagFailureLogged = true;
    auto now = GetTickCount64();
    std::wstring line = L"tls-diag host=" + this->diagHost
        + L" https=" + std::to_wstring(this->diagHttps ? 1 : 0)
        + L" stage=" + stage
        + L" winhttpError=" + std::to_wstring(error)
        + L" elapsedMs=" + std::to_wstring((unsigned long long)(now - this->diagStartTick))
        + L" lastStage=" + this->diagLastStage
        + L" lastStageElapsedMs=" + std::to_wstring((unsigned long long)(now - this->diagLastStageTick))
        + L" secureFailureFlags=" + HexDword(this->diagSecureFailureFlags)
        + L" secureFailure=" + SecureFailureFlagNames(this->diagSecureFailureFlags)
        + L" timeoutsMs=resolve:" + std::to_wstring(kTimeoutResolveMs)
        + L",connect:" + std::to_wstring(kTimeoutConnectMs)
        + L",send:" + std::to_wstring(kTimeoutSendMs)
        + L",receive:" + std::to_wstring(kTimeoutReceiveMs);
    if (this->diagHttps && this->request)
    {
        DWORD securityFlags = 0;
        DWORD flagsSize = sizeof(securityFlags);
        if (WinHttpQueryOption(this->request, WINHTTP_OPTION_SECURITY_FLAGS, &securityFlags, &flagsSize))
        {
            line += L" securityFlags=" + HexDword(securityFlags);
        }
        else
        {
            line += L" securityFlagsQueryError=" + std::to_wstring(GetLastError());
        }
        PCCERT_CONTEXT cert = nullptr;
        DWORD certSize = sizeof(cert);
        if (WinHttpQueryOption(this->request, WINHTTP_OPTION_SERVER_CERT_CONTEXT, &cert, &certSize) && cert)
        {
            line += CertMetadata(cert);
            CertFreeCertificateContext(cert);
        }
        else
        {
            line += L" certContextQueryError=" + std::to_wstring(GetLastError());
        }
    }
    this->diagLogger(line);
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
    LogFailureDetail(error, L"async-error");
    if (TryBroadcastRootRetry(error))
    {
        Close();
        return;
    }
    auto callback = std::exchange(errorCallback, nullptr);
    if (callback)
    {
        callback(error);
    }
    Close();
}


bool ProxyRequest::TryBroadcastRootRetry(DWORD error)
{
    if (!this->certRetryAllowed || !this->retrySession || !this->retrySessionHandle
        || error != ERROR_WINHTTP_SECURE_FAILURE)
    {
        return false;
    }
    // Only an unknown-CA failure is eligible. CN/date/revoked/usage
    // failures must stay failures. (Flags may be 0 when the failure
    // surfaced synchronously; the chain verification below is the
    // real gate in that case.)
    DWORD flags = this->diagSecureFailureFlags;
    if (flags & (WINHTTP_CALLBACK_STATUS_FLAG_CERT_CN_INVALID
        | WINHTTP_CALLBACK_STATUS_FLAG_CERT_DATE_INVALID
        | WINHTTP_CALLBACK_STATUS_FLAG_CERT_REVOKED
        | WINHTTP_CALLBACK_STATUS_FLAG_CERT_WRONG_USAGE
        | WINHTTP_CALLBACK_STATUS_FLAG_INVALID_CERT))
    {
        return false;
    }
    if (flags != 0 && !(flags & WINHTTP_CALLBACK_STATUS_FLAG_INVALID_CA))
    {
        return false;
    }
    PCCERT_CONTEXT cert = nullptr;
    DWORD certSize = sizeof(cert);
    if (!this->request
        || !WinHttpQueryOption(this->request, WINHTTP_OPTION_SERVER_CERT_CONTEXT, &cert, &certSize)
        || !cert)
    {
        if (this->diagLogger)
        {
            this->diagLogger(L"tls-diag broadcast-root-retry host=" + this->diagHost
                + L" result=skipped reason=no-server-cert");
        }
        return false;
    }
    std::wstring detail;
    bool verified = VerifyAgainstBroadcastRoot(cert, this->diagHost, detail);
    CertFreeCertificateContext(cert);
    if (this->diagLogger)
    {
        this->diagLogger(L"tls-diag broadcast-root-retry host=" + this->diagHost
            + L" result=" + (verified ? L"verified-retrying" : L"verification-failed")
            + L" " + detail);
    }
    if (!verified)
    {
        return false;
    }
    // Re-issue once ignoring only the unknown-CA error; WinHTTP
    // still checks CN, validity period and revocation on the retry.
    DWORD retryError = 0;
    const wchar_t* retryStage = L"";
    auto errorCb = this->errorCallback;
    auto cb = this->callback;
    if (!StartAttempt(*this->retrySession, this->retrySessionHandle,
        this->retryUrl, this->retryVerb, this->payload, this->retryHeaders,
        errorCb, cb, &retryError, &retryStage,
        true, false))
    {
        if (this->diagLogger)
        {
            this->diagLogger(L"tls-diag broadcast-root-retry host=" + this->diagHost
                + L" result=retry-start-failed stage=" + retryStage
                + L" winhttpError=" + std::to_wstring(retryError));
        }
        return false;
    }
    this->errorCallback = nullptr;
    this->callback = nullptr;
    return true;
}

void ProxyRequest::AsyncCallback(HINTERNET hInternet, DWORD dwInternetStatus, LPVOID lpvStatusInformation, DWORD dwStatusInformationLength)
{
    switch (dwInternetStatus)
    {
    case WINHTTP_CALLBACK_STATUS_RESOLVING_NAME:
        DiagStage(L"resolving-name");
        break;
    case WINHTTP_CALLBACK_STATUS_NAME_RESOLVED:
        DiagStage(L"name-resolved");
        break;
    case WINHTTP_CALLBACK_STATUS_CONNECTING_TO_SERVER:
        DiagStage(L"connecting");
        break;
    case WINHTTP_CALLBACK_STATUS_CONNECTED_TO_SERVER:
        DiagStage(L"connected");
        break;
    case WINHTTP_CALLBACK_STATUS_SENDING_REQUEST:
        DiagStage(L"sending-request");
        break;
    case WINHTTP_CALLBACK_STATUS_REQUEST_SENT:
        DiagStage(L"request-sent");
        break;
    case WINHTTP_CALLBACK_STATUS_RECEIVING_RESPONSE:
        DiagStage(L"receiving-response");
        break;
    case WINHTTP_CALLBACK_STATUS_RESPONSE_RECEIVED:
        DiagStage(L"response-received");
        break;
    case WINHTTP_CALLBACK_STATUS_SECURE_FAILURE:
    {
        if (lpvStatusInformation && dwStatusInformationLength >= sizeof(DWORD))
        {
            this->diagSecureFailureFlags = *(DWORD*)lpvStatusInformation;
        }
        DiagStage(L"secure-failure");
        if (this->diagLogger)
        {
            auto now = GetTickCount64();
            this->diagLogger(L"tls-diag secure-failure host=" + this->diagHost
                + L" elapsedMs=" + std::to_wstring((unsigned long long)(now - this->diagStartTick))
                + L" secureFailureFlags=" + HexDword(this->diagSecureFailureFlags)
                + L" secureFailure=" + SecureFailureFlagNames(this->diagSecureFailureFlags));
        }
        break;
    }
    case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
    {
        DiagStage(L"send-complete");
        if (!WinHttpReceiveResponse(hInternet, nullptr))
        {
            Fail();
            return;
        }
        break;
    }
    case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
    {
        DiagStage(L"headers-available");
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

bool ProxyRequest::StartAttempt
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
)
{
    auto fail = [startError, startStage](const wchar_t* stage) {
        if (startError) { *startError = GetLastError(); }
        if (startStage) { *startStage = stage; }
        return false;
    };
    if (url.empty() || verb.empty() || !sessionHandle)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return fail(L"arguments");
    }
    URL_COMPONENTSW components = { sizeof(URL_COMPONENTSW) };
    components.dwHostNameLength = 1;
    components.dwUrlPathLength = 1;
    components.dwExtraInfoLength = 1;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &components))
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
    auto request = WinHttpOpenRequest(connect, verb.c_str(), urlPath.c_str(), nullptr, WINHTTP_NO_REFERER, acceptTypes, https ? WINHTTP_FLAG_SECURE : 0);
    if (!request)
    {
        auto error = GetLastError();
        WinHttpCloseHandle(connect);
        SetLastError(error);
        return fail(L"open-request");
    }
    std::unique_ptr<ProxyRequest> preq(new ProxyRequest(connect, request, std::move(errorCallback), std::move(callback), std::move(payload)));
    preq->diagLogger = session.GetDiagLogger();
    preq->diagHost = hostName;
    preq->diagHttps = https;
    preq->diagStartTick = GetTickCount64();
    preq->diagLastStageTick = preq->diagStartTick;
    preq->retrySession = &session;
    preq->retrySessionHandle = sessionHandle;
    preq->retryUrl = url;
    preq->retryVerb = verb;
    preq->retryHeaders = headers;
    preq->certRetryAllowed = allowCertRetry && https && !ignoreUnknownCa
        && session.GetBroadcastRootCert() && !session.GetIgnoreCertificateErrors();
    // 証明書検証は既定で有効。iniで明示的に許可された場合
    // (ProxyIgnoreCertificateErrors=1) のみ検証を無効化する
    if (https && ignoreUnknownCa)
    {
        // Broadcast-root retry: the chain was already verified
        // against the embedded official root. Ignore only the
        // unknown-CA error; CN/date/revocation checks stay on.
        DWORD securityFlags = SECURITY_FLAG_IGNORE_UNKNOWN_CA;
        if (!WinHttpSetOption(request, WINHTTP_OPTION_SECURITY_FLAGS, &securityFlags, sizeof(securityFlags)))
        {
            return fail(L"security-flags");
        }
    }
    else if (https && session.GetIgnoreCertificateErrors())
    {
        DWORD securityFlags = SECURITY_FLAG_IGNORE_ALL_CERT_ERRORS;
        if (!WinHttpSetOption(request, WINHTTP_OPTION_SECURITY_FLAGS, &securityFlags, sizeof(securityFlags)))
        {
            return fail(L"security-flags");
        }
    }
    if (WinHttpSetStatusCallback(request, StaticAsyncCallback, WINHTTP_CALLBACK_FLAG_ALL_NOTIFICATIONS, 0) == WINHTTP_INVALID_STATUS_CALLBACK)
    {
        return fail(L"status-callback");
    }
    // ヘッダ追加は失敗してもリクエスト全体を落とさない。
    // 最初の失敗を警告として呼び出し側へ返し (startError/startStage)、
    // そのヘッダだけ飛ばして送信を続ける。
    auto addHeader = [&](const std::wstring& headerLine, const wchar_t* stage) {
        // ADD|REPLACE: 既存なら置き換え、無ければ追加する。
        // REPLACE単独だと、まだ存在しないヘッダ (User-Agent等。
        // WinHttpOpenでUA未指定のため既定では付かない) に対して
        // ERROR_WINHTTP_HEADER_NOT_FOUND (12150) で失敗する。
        if (!WinHttpAddRequestHeaders(request, headerLine.data(), (DWORD)headerLine.size(),
            WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE))
        {
            if (startError && *startError == 0)
            {
                *startError = GetLastError();
            }
            if (startStage && (*startStage == nullptr || (*startStage)[0] == L'\0'))
            {
                *startStage = stage;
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
        if (header.first.empty() || header.second.empty())
        {
            continue;
        }
        auto headerLine = header.first + L": " + header.second;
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
        auto sendError = GetLastError();
        preq->DiagStage(L"send-request-sync");
        preq->LogFailureDetail(sendError, L"send-request-sync");
        if (preq->TryBroadcastRootRetry(sendError))
        {
            return true;
        }
        SetLastError(sendError);
        return fail(L"send-request");
    }
    // AsyncCallback中でdelete thisされる
    preq.release();
    return true;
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
    if (!url || !verb)
    {
        if (startError) { *startError = ERROR_INVALID_PARAMETER; }
        if (startStage) { *startStage = L"arguments"; }
        return false;
    }
    std::vector<std::pair<std::wstring, std::wstring>> ownedHeaders;
    for (auto&& header : headers)
    {
        if (header.first && header.second)
        {
            ownedHeaders.push_back({ header.first, header.second });
        }
    }
    DWORD firstError = 0;
    const wchar_t* firstStage = L"";
    if (StartAttempt(session, session.GetSession(), url, verb, payload, ownedHeaders,
        errorCallback, callback, &firstError, &firstStage, false, true))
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
        if (StartAttempt(session, direct, url, verb, std::move(payload), ownedHeaders,
            std::move(errorCallback), std::move(callback), &retryError, &retryStage, false, true))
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
            WinHttpSetTimeouts(handle, kTimeoutResolveMs, kTimeoutConnectMs, kTimeoutSendMs, kTimeoutReceiveMs);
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

void ProxySession::SetDiagLogger(std::function<void(const std::wstring&)> logger)
{
    this->diagLogger = std::move(logger);
}

std::function<void(const std::wstring&)> ProxySession::GetDiagLogger() const
{
    return this->diagLogger;
}

void ProxySession::SetIgnoreCertificateErrors(bool ignore)
{
    this->ignoreCertificateErrors = ignore;
}

bool ProxySession::GetIgnoreCertificateErrors() const
{
    return this->ignoreCertificateErrors;
}

void ProxySession::SetBroadcastRootCert(bool enable)
{
    this->broadcastRootCert = enable;
}

bool ProxySession::GetBroadcastRootCert() const
{
    return this->broadcastRootCert;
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
