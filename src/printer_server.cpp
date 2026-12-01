#include "printer_server.h"

#include "localization.h"
#include "mdns_guard.h"

#include <objidl.h>
#include <gdiplus.h>
#include <winreg.h>
#include <climits>
#include <cctype>
#include <cstring>
#include <random>

namespace {

constexpr std::size_t kMaxRawJobBytes = 256U * 1024U * 1024U;
constexpr std::size_t kMaxHttpRequestBytes = 64U * 1024U * 1024U;
constexpr std::size_t kMaxConcurrentClients = 32;
constexpr int kClientTimeoutMs = 120000;

// Use the actual accepted TCP peer, not a client-supplied HTTP header.
std::wstring ClientIpLabel(const sockaddr_in& clientAddress) {
    char addressBuffer[64] = {};
    if (::InetNtopA(AF_INET, &clientAddress.sin_addr, addressBuffer, sizeof(addressBuffer)) == nullptr) {
        return L"Unknown-IP";
    }
    return Utf8ToWide(addressBuffer);
}

// Put the IP first so it remains visible even when the queue column is narrow.
std::wstring BuildPrintJobName(const std::wstring& clientIp, const wchar_t* originalName) {
    return clientIp + L" - " + originalName;
}

std::wstring SanitizeToken(const std::wstring& value) {
    std::wstring output;
    output.reserve(value.size());
    for (wchar_t ch : value) {
        if ((ch >= L'0' && ch <= L'9') || (ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z')) {
            output.push_back(ch);
        } else {
            output.push_back(L'_');
        }
    }
    output = Trim(output);
    return output.empty() ? L"HOST" : output;
}

std::wstring MakeTcpPortName(const std::wstring& hostName, int port) {
    return L"IP_" + SanitizeToken(hostName) + L"_" + std::to_wstring(port);
}

std::wstring GetWindowsDirectoryPath() {
    const std::wstring windowsDir = GetEnvVar(L"WINDIR");
    return windowsDir.empty() ? L"C:\\Windows" : windowsDir;
}

std::wstring NormalizePathForCompare(const std::wstring& path) {
    std::wstring normalized = path;
    std::replace(normalized.begin(), normalized.end(), L'/', L'\\');
    normalized = Trim(normalized);
    if (!normalized.empty() && normalized.back() == L'\\') {
        normalized.pop_back();
    }
    return ToLowerCopy(normalized);
}

bool PathStartsWith(const std::wstring& value, const std::wstring& prefix) {
    const std::wstring left = NormalizePathForCompare(value);
    const std::wstring right = NormalizePathForCompare(prefix);
    if (right.empty() || left.size() < right.size()) {
        return false;
    }
    if (left.compare(0, right.size(), right) != 0) {
        return false;
    }
    return left.size() == right.size() || left[right.size()] == L'\\';
}

std::wstring GetExecutablePath() {
    wchar_t buffer[MAX_PATH] = {};
    ::GetModuleFileNameW(nullptr, buffer, MAX_PATH);
    return buffer;
}

bool SendAll(SOCKET socketHandle, const char* data, std::size_t size) {
    std::size_t sent = 0;
    while (sent < size) {
        const std::size_t remaining = size - sent;
        const int chunk = static_cast<int>(std::min<std::size_t>(remaining, INT_MAX));
        const int result = ::send(socketHandle, data + sent, chunk, 0);
        if (result <= 0) {
            return false;
        }
        sent += static_cast<std::size_t>(result);
    }
    return true;
}

std::wstring GetRegistryStringValue(HKEY rootKey, const std::wstring& subKey, const std::wstring& valueName) {
    HKEY keyHandle = nullptr;
    if (::RegOpenKeyExW(rootKey, subKey.c_str(), 0, KEY_READ, &keyHandle) != ERROR_SUCCESS) {
        return std::wstring();
    }

    DWORD type = 0;
    DWORD size = 0;
    std::wstring result;
    if (::RegQueryValueExW(keyHandle, valueName.c_str(), nullptr, &type, nullptr, &size) == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ)) {
        std::vector<wchar_t> buffer(size / sizeof(wchar_t) + 1, L'\0');
        if (::RegQueryValueExW(keyHandle, valueName.c_str(), nullptr, &type, reinterpret_cast<LPBYTE>(buffer.data()), &size) == ERROR_SUCCESS) {
            result.assign(buffer.data());
        }
    }

    ::RegCloseKey(keyHandle);
    return result;
}

std::vector<std::wstring> GetStartupValueNames() {
    return {kStartupValueName, L"PrtEasyServerCpp", L"PrinterOneManager"};
}

std::wstring GetDriverInfPathFromRegistry(const std::wstring& driverName, const std::wstring& environmentName) {
    const std::vector<std::wstring> environments = {
        environmentName,
        L"Windows x64",
        L"Windows NT x86"
    };
    const std::vector<std::wstring> versions = {
        L"Version-4",
        L"Version-3",
        L"Version-2"
    };

    for (const std::wstring& env : environments) {
        if (Trim(env).empty()) {
            continue;
        }
        for (const std::wstring& version : versions) {
            const std::wstring keyPath = L"SYSTEM\\CurrentControlSet\\Control\\Print\\Environments\\" + env +
                                         L"\\Drivers\\" + version + L"\\" + driverName;
            std::wstring infPath = GetRegistryStringValue(HKEY_LOCAL_MACHINE, keyPath, L"InfPath");
            infPath = Trim(infPath);
            if (infPath.empty()) {
                continue;
            }
            if (infPath.find(L":\\") == std::wstring::npos) {
                infPath = JoinPath(JoinPath(GetEnvVar(L"WINDIR").empty() ? L"C:\\Windows" : GetEnvVar(L"WINDIR"), L"INF"), infPath);
            }
            if (FileExists(infPath)) {
                return infPath;
            }
        }
    }
    return std::wstring();
}

std::vector<std::wstring> SplitMultiSz(const wchar_t* multiString) {
    std::vector<std::wstring> values;
    if (multiString == nullptr) {
        return values;
    }

    const wchar_t* current = multiString;
    while (*current != L'\0') {
        std::wstring item = current;
        if (!Trim(item).empty()) {
            values.push_back(item);
        }
        current += item.size() + 1;
    }
    return values;
}

std::string MakeAsciiDownloadName(const std::wstring& name) {
    const std::string utf8 = WideToUtf8(name);
    std::string output;
    output.reserve(utf8.size());
    for (unsigned char ch : utf8) {
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == '-') {
            output.push_back(static_cast<char>(ch));
        } else {
            output.push_back('_');
        }
    }
    if (output.empty()) {
        output = "download.bin";
    }
    return output;
}

std::string BuildHttpHeaderLine(const std::string& key, const std::string& value) {
    return key + ": " + value + "\r\n";
}

std::size_t ParseContentLength(const std::string& headers) {
    std::string lower = headers;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    const std::string key = "content-length:";
    const std::size_t position = lower.find(key);
    if (position == std::string::npos) {
        return 0;
    }
    const std::size_t valueStart = position + key.size();
    const std::size_t valueEnd = lower.find("\r\n", valueStart);
    const std::string value = Trim(lower.substr(valueStart, valueEnd - valueStart));
    if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos) {
        return 0;
    }
    const unsigned long long parsed = _strtoui64(value.c_str(), nullptr, 10);
    return parsed > kMaxHttpRequestBytes ? kMaxHttpRequestBytes + 1 : static_cast<std::size_t>(parsed);
}

std::string ReadHttpRequest(SOCKET socketHandle, std::size_t* headerEnd, bool* tooLarge) {
    std::string request;
    request.reserve(4096);
    char buffer[2048] = {};
    while (request.find("\r\n\r\n") == std::string::npos && request.size() < 16384) {
        const int received = ::recv(socketHandle, buffer, sizeof(buffer), 0);
        if (received <= 0) {
            break;
        }
        request.append(buffer, buffer + received);
    }
    const std::size_t split = request.find("\r\n\r\n");
    if (split == std::string::npos) {
        return std::string();
    }
    *headerEnd = split + 4;
    std::string lowerHeaders = request.substr(0, *headerEnd);
    std::transform(lowerHeaders.begin(), lowerHeaders.end(), lowerHeaders.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    if (lowerHeaders.find("expect: 100-continue") != std::string::npos) {
        static const char continueResponse[] = "HTTP/1.1 100 Continue\r\n\r\n";
        SendAll(socketHandle, continueResponse, sizeof(continueResponse) - 1);
    }
    if (lowerHeaders.find("transfer-encoding: chunked") != std::string::npos) {
        std::string encoded = request.substr(*headerEnd);
        std::string decoded;
        std::size_t position = 0;
        while (true) {
            std::size_t lineEnd = encoded.find("\r\n", position);
            while (lineEnd == std::string::npos) {
                const int received = ::recv(socketHandle, buffer, sizeof(buffer), 0);
                if (received <= 0) return std::string();
                encoded.append(buffer, buffer + received);
                lineEnd = encoded.find("\r\n", position);
            }
            std::string sizeText = encoded.substr(position, lineEnd - position);
            const std::size_t extension = sizeText.find(';');
            if (extension != std::string::npos) sizeText.resize(extension);
            char* end = nullptr;
            const unsigned long long chunkSize = std::strtoull(sizeText.c_str(), &end, 16);
            if (end == sizeText.c_str() || *end != '\0' || chunkSize > kMaxHttpRequestBytes - decoded.size()) {
                *tooLarge = chunkSize > kMaxHttpRequestBytes - decoded.size();
                return std::string();
            }
            position = lineEnd + 2;
            while (encoded.size() < position + chunkSize + 2) {
                const int received = ::recv(socketHandle, buffer, sizeof(buffer), 0);
                if (received <= 0) return std::string();
                encoded.append(buffer, buffer + received);
            }
            if (chunkSize == 0) break;
            decoded.append(encoded, position, static_cast<std::size_t>(chunkSize));
            position += static_cast<std::size_t>(chunkSize) + 2;
        }
        request.resize(*headerEnd);
        request += decoded;
        return request;
    }
    const std::size_t contentLength = ParseContentLength(request.substr(0, *headerEnd));
    if (contentLength > kMaxHttpRequestBytes) {
        *tooLarge = true;
        return request;
    }
    const std::size_t expectedSize = *headerEnd + contentLength;
    while (request.size() < expectedSize) {
        const std::size_t remaining = expectedSize - request.size();
        const int received = ::recv(socketHandle, buffer,
                                    static_cast<int>(std::min<std::size_t>(sizeof(buffer), remaining)), 0);
        if (received <= 0) {
            return std::string();
        }
        request.append(buffer, buffer + received);
    }
    return request;
}

void AppendIppU16(std::string& output, unsigned short value) {
    output.push_back(static_cast<char>((value >> 8) & 0xFF));
    output.push_back(static_cast<char>(value & 0xFF));
}

void AppendIppU32(std::string& output, unsigned long value) {
    output.push_back(static_cast<char>((value >> 24) & 0xFF));
    output.push_back(static_cast<char>((value >> 16) & 0xFF));
    output.push_back(static_cast<char>((value >> 8) & 0xFF));
    output.push_back(static_cast<char>(value & 0xFF));
}

void AppendIppAttribute(std::string& output, unsigned char tag, const std::string& name, const std::string& value) {
    output.push_back(static_cast<char>(tag));
    AppendIppU16(output, static_cast<unsigned short>(name.size()));
    output.append(name);
    AppendIppU16(output, static_cast<unsigned short>(value.size()));
    output.append(value);
}

void AppendIppIntegerAttribute(std::string& output, unsigned char tag, const std::string& name, unsigned long value) {
    output.push_back(static_cast<char>(tag));
    AppendIppU16(output, static_cast<unsigned short>(name.size()));
    output.append(name);
    AppendIppU16(output, 4);
    AppendIppU32(output, value);
}

void AppendIppBooleanAttribute(std::string& output, const std::string& name, bool value) {
    output.push_back(0x22);
    AppendIppU16(output, static_cast<unsigned short>(name.size()));
    output.append(name);
    AppendIppU16(output, 1);
    output.push_back(value ? 1 : 0);
}

void AppendIppRangeAttribute(std::string& output, const std::string& name, unsigned long lower, unsigned long upper) {
    output.push_back(0x33);
    AppendIppU16(output, static_cast<unsigned short>(name.size()));
    output.append(name);
    AppendIppU16(output, 8);
    AppendIppU32(output, lower);
    AppendIppU32(output, upper);
}

void AppendIppResolutionAttribute(std::string& output, const std::string& name, unsigned long dpi) {
    output.push_back(0x32);
    AppendIppU16(output, static_cast<unsigned short>(name.size()));
    output.append(name);
    AppendIppU16(output, 9);
    AppendIppU32(output, dpi);
    AppendIppU32(output, dpi);
    output.push_back(3);  // dots-per-inch
}

void AppendDnsU16(std::string& output, unsigned short value) {
    AppendIppU16(output, value);
}

void AppendDnsU32(std::string& output, unsigned long value) {
    AppendIppU32(output, value);
}

void AppendDnsName(std::string& output, const std::string& name) {
    std::size_t start = 0;
    while (start < name.size()) {
        const std::size_t dot = name.find('.', start);
        const std::size_t length = (dot == std::string::npos ? name.size() : dot) - start;
        output.push_back(static_cast<char>(std::min<std::size_t>(length, 63)));
        output.append(name, start, std::min<std::size_t>(length, 63));
        if (dot == std::string::npos) break;
        start = dot + 1;
    }
    output.push_back('\0');
}

void AppendDnsRecord(std::string& output,
                     const std::string& name,
                     unsigned short type,
                     unsigned short recordClass,
                     const std::string& data,
                     bool legacy = false) {
    AppendDnsName(output, name);
    AppendDnsU16(output, type);
    AppendDnsU16(output, legacy ? (recordClass & 0x7fff) : recordClass);
    AppendDnsU32(output, legacy ? 10 : 120);
    AppendDnsU16(output, static_cast<unsigned short>(data.size()));
    output.append(data);
}

std::string MakePrinterUuid(const WebPrinterEntry& entry) {
    const std::string seed = WideToUtf8(entry.hostName + L"|" + entry.printerName) + "|" + std::to_string(entry.index);
    std::uint64_t first = 1469598103934665603ULL;
    std::uint64_t second = 1099511628211ULL;
    for (unsigned char ch : seed) {
        first = (first ^ ch) * 1099511628211ULL;
        second = (second + ch) * 1469598103934665603ULL;
    }
    char uuid[64] = {};
    sprintf_s(uuid, "%08x-%04x-%04x-%04x-%012llx",
              static_cast<unsigned int>(first >> 32),
              static_cast<unsigned int>((first >> 16) & 0xFFFF),
              static_cast<unsigned int>((first & 0x0FFF) | 0x4000),
              static_cast<unsigned int>(((second >> 48) & 0x3FFF) | 0x8000),
              static_cast<unsigned long long>(second & 0x0000FFFFFFFFFFFFULL));
    return uuid;
}

std::string MakeMdnsResponse(const WebPrinterEntry& entry,
                             int webPort,
                             const std::string& browseService,
                             const mdns::Question* question = nullptr,
                             bool legacy = false,
                             std::uint16_t queryId = 0) {
    const std::string safeName = ReplaceAll(WideToUtf8(entry.printerName), ".", "_");
    const bool flagship = browseService == "_printer._tcp.local";
    const std::string instance = safeName + (flagship ? "._printer._tcp.local" : "._ipp._tcp.local");
    const std::string host = WideToUtf8(entry.hostName) + ".local";
    const std::string uuid = MakePrinterUuid(entry);

    std::string ptr;
    AppendDnsName(ptr, instance);

    // Apple 會檢查 PTR 的附加記錄；每台分開回覆也可避免多印表機時 UDP 封包被分割。
    std::string srv;
    AppendDnsU16(srv, 0);
    AppendDnsU16(srv, 0);
    AppendDnsU16(srv, flagship ? 0 : static_cast<unsigned short>(webPort));
    AppendDnsName(srv, host);

    std::string txt;
    if (!flagship) {
        const std::vector<std::string> txtValues = {
            "txtvers=1", "qtotal=1", "rp=ipp/" + std::to_string(entry.index),
            "ty=" + WideToUtf8(entry.driverName), "product=(" + WideToUtf8(entry.driverName) + ")",
            "pdl=image/urf,image/jpeg,image/png", "URF=W8,SRGB24,CP1,RS300",
            "note=PrtEasyServer", "Color=T", "Duplex=F", "air=none", "priority=50", "kind=document", "PaperMax=isoA4-A4",
            "adminurl=http://" + WideToUtf8(entry.hostIp) + ":" + std::to_string(webPort) + "/",
            "UUID=" + uuid, "Copies=F", "Collate=F", "Scan=F", "Fax=F"
        };
        for (const std::string& value : txtValues) {
            txt.push_back(static_cast<char>(std::min<std::size_t>(value.size(), 255)));
            txt.append(value, 0, std::min<std::size_t>(value.size(), 255));
        }
    }

    std::string address(4, '\0');
    IN_ADDR ipv4{};
    if (::InetPtonA(AF_INET, WideToUtf8(entry.hostIp).c_str(), &ipv4) == 1) {
        std::memcpy(&address[0], &ipv4, 4);
    }
    // Answer the actual question. Browse replies retain PTR + SRV/TXT/A;
    // directed instance queries answer SRV/TXT with the address as additional.
    const bool direct = question && question->instance;
    const bool wantSrv = direct && (question->type == mdns::kSrv || question->type == mdns::kAny);
    const bool wantTxt = direct && (question->type == mdns::kTxt || question->type == mdns::kAny);
    std::string answers;
    std::string additional;
    unsigned short answerCount = 0;
    unsigned short additionalCount = 0;
    if (!direct) {
        AppendDnsRecord(answers, browseService, mdns::kPtr, 1, ptr, legacy);
        ++answerCount;
    }
    AppendDnsRecord(wantSrv ? answers : additional, instance, mdns::kSrv, 0x8001, srv, legacy);
    if (wantSrv) ++answerCount; else ++additionalCount;
    AppendDnsRecord(wantTxt ? answers : additional, instance, mdns::kTxt, 0x8001, txt, legacy);
    if (wantTxt) ++answerCount; else ++additionalCount;
    AppendDnsRecord(additional, host, 1, 0x8001, address, legacy);
    ++additionalCount;

    std::string packet;
    AppendDnsU16(packet, legacy ? queryId : 0);
    AppendDnsU16(packet, 0x8400);
    AppendDnsU16(packet, legacy && question ? 1 : 0);
    AppendDnsU16(packet, answerCount);
    AppendDnsU16(packet, 0);
    AppendDnsU16(packet, additionalCount);
    if (legacy && question) {
        AppendDnsName(packet, question->wireName);
        AppendDnsU16(packet, question->type);
        AppendDnsU16(packet, question->qclass);
    }
    packet += answers;
    packet += additional;
    return packet;
}

struct MdnsInterface {
    IN_ADDR address{};
    unsigned int prefix = 0;
};

std::vector<MdnsInterface> EnumerateMdnsInterfaces() {
    ULONG size = 0;
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    if (::GetAdaptersAddresses(AF_INET, flags, nullptr, nullptr, &size) != ERROR_BUFFER_OVERFLOW || size == 0) return {};
    std::vector<unsigned char> buffer(size);
    ULONG status = ERROR_BUFFER_OVERFLOW;
    for (int attempt = 0; attempt < 3 && status == ERROR_BUFFER_OVERFLOW; ++attempt) {
        buffer.resize(size);
        status = ::GetAdaptersAddresses(AF_INET, flags, nullptr,
            reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &size);
    }
    if (status != NO_ERROR) return {};
    std::vector<MdnsInterface> result;
    auto* adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
    for (auto* adapter = adapters; adapter != nullptr; adapter = adapter->Next) {
        // Do not broadcast discovery over loopback, tunnels or interfaces
        // that explicitly do not support multicast. Valid virtual LANs can
        // still be used, rather than guessing from a localized adapter name.
        if (adapter->OperStatus != IfOperStatusUp ||
            adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK ||
            adapter->IfType == IF_TYPE_TUNNEL ||
            (adapter->Flags & IP_ADAPTER_NO_MULTICAST)) continue;
        for (auto* unicast = adapter->FirstUnicastAddress; unicast != nullptr; unicast = unicast->Next) {
            if (!unicast->Address.lpSockaddr || unicast->Address.lpSockaddr->sa_family != AF_INET) continue;
            const IN_ADDR address = reinterpret_cast<const sockaddr_in*>(unicast->Address.lpSockaddr)->sin_addr;
            const ULONG hostOrder = ntohl(address.s_addr);
            const unsigned int prefix = unicast->OnLinkPrefixLength;
            if (!hostOrder || (hostOrder >> 24) == 127 || (hostOrder >> 16) == 0xA9FE ||
                (hostOrder >> 28) >= 14 || prefix == 0 || prefix > 32) continue;
            const auto duplicate = std::find_if(result.begin(), result.end(), [&address](const MdnsInterface& existing) {
                return existing.address.s_addr == address.s_addr;
            });
            if (duplicate == result.end()) result.push_back({address, prefix});
        }
    }
    return result;
}

const MdnsInterface* MatchMdnsInterface(const std::vector<MdnsInterface>& interfaces, const sockaddr_in& peer) {
    const std::uint32_t peerAddress = ntohl(peer.sin_addr.s_addr);
    if (!peerAddress || (peerAddress >> 28) >= 14) return nullptr;
    const MdnsInterface* best = nullptr;
    for (const auto& iface : interfaces) {
        if (!mdns::MatchesSubnet(ntohl(iface.address.s_addr), iface.prefix, peerAddress)) continue;
        if (!best || iface.prefix > best->prefix) best = &iface;
    }
    return best;
}

std::string MdnsInstanceName(const WebPrinterEntry& entry, const std::string& service) {
    // Match the same sanitized instance label that MakeMdnsResponse advertises.
    std::string label = ReplaceAll(WideToUtf8(entry.printerName), ".", "_");
    if (label.size() > 63) label.resize(63);
    return mdns::LowerAscii(label + "." + service);
}

std::string ReadIppStringAttribute(const std::string& body, const std::string& wantedName, std::size_t* documentOffset) {
    std::size_t position = 8;
    std::string currentName;
    while (position < body.size()) {
        const unsigned char tag = static_cast<unsigned char>(body[position++]);
        if (tag == 0x03) {
            if (documentOffset) {
                *documentOffset = position;
            }
            return std::string();
        }
        if (tag <= 0x0F) {
            continue;
        }
        if (position + 2 > body.size()) break;
        const std::size_t nameLength = (static_cast<unsigned char>(body[position]) << 8) |
                                       static_cast<unsigned char>(body[position + 1]);
        position += 2;
        if (position + nameLength + 2 > body.size()) break;
        if (nameLength > 0) currentName.assign(body.data() + position, nameLength);
        position += nameLength;
        const std::size_t valueLength = (static_cast<unsigned char>(body[position]) << 8) |
                                        static_cast<unsigned char>(body[position + 1]);
        position += 2;
        if (position + valueLength > body.size()) break;
        if (currentName == wantedName) return body.substr(position, valueLength);
        position += valueLength;
    }
    return std::string();
}

std::string DetectRawDataDescription(const std::vector<unsigned char>& data) {
    if (data.empty()) {
        return "empty";
    }
    if (data.size() >= 44 &&
        data[0] == 0x01 && data[1] == 0x00 && data[2] == 0x00 && data[3] == 0x00 &&
        data[40] == 0x20 && data[41] == 0x45 && data[42] == 0x4D && data[43] == 0x46) {
        return "EMF";
    }
    if (data.size() >= 9 &&
        data[0] == 0x1B && data[1] == '%' && data[2] == '-' &&
        data[3] == '1' && data[4] == '2' && data[5] == '3' &&
        data[6] == '4' && data[7] == '5' && data[8] == 'X') {
        const std::size_t inspectSize = std::min<std::size_t>(data.size(), 4096);
        const std::string header(reinterpret_cast<const char*>(data.data()), inspectSize);
        if (header.find("ENTER LANGUAGE = QPDL") != std::string::npos ||
            header.find("ENTER LANGUAGE=QPDL") != std::string::npos) {
            return "QPDL/Samsung SPL";
        }
        if (header.find("ENTER LANGUAGE = PCL") != std::string::npos ||
            header.find("ENTER LANGUAGE=PCL") != std::string::npos ||
            header.find("@PJL") != std::string::npos) {
            return "PCL/PJL";
        }
        return "PJL";
    }
    if (data.size() >= 2 && data[0] == 0x1B && data[1] == 0x25) {
        return "PCL/PJL";
    }
    if (data.size() >= 4 && data[0] == '%' && data[1] == 'P' && data[2] == 'D' && data[3] == 'F') {
        return "PDF";
    }
    if (data.size() >= 4 && data[0] == '%' && data[1] == '!' && data[2] == 'P' && data[3] == 'S') {
        return "PostScript";
    }
    if (!data.empty() && data[0] == 0x1B) {
        return "ESC/P";
    }
    return "RAW";
}

std::wstring NormalizeDatatypeValue(const std::wstring& value) {
    return ToLowerCopy(Trim(value));
}

bool IsEmfDatatype(const std::wstring& datatype) {
    return NormalizeDatatypeValue(datatype).find(L"emf") != std::wstring::npos;
}

std::wstring FindMatchingDatatype(const std::vector<std::wstring>& supportedDatatypes,
                                  const std::vector<std::wstring>& candidates) {
    for (const std::wstring& candidate : candidates) {
        const std::wstring normalizedCandidate = NormalizeDatatypeValue(candidate);
        if (normalizedCandidate.empty()) {
            continue;
        }
        for (const std::wstring& supported : supportedDatatypes) {
            if (NormalizeDatatypeValue(supported) == normalizedCandidate) {
                return supported;
            }
        }
    }
    return std::wstring();
}

std::wstring FindFirstNonEmfDatatype(const std::vector<std::wstring>& supportedDatatypes) {
    for (const std::wstring& supported : supportedDatatypes) {
        if (!Trim(supported).empty() && !IsEmfDatatype(supported)) {
            return supported;
        }
    }
    return std::wstring();
}

unsigned long ReadBigEndianU32(const std::vector<unsigned char>& data, std::size_t offset) {
    return (static_cast<unsigned long>(data[offset]) << 24) |
           (static_cast<unsigned long>(data[offset + 1]) << 16) |
           (static_cast<unsigned long>(data[offset + 2]) << 8) |
           static_cast<unsigned long>(data[offset + 3]);
}

bool PrintUrfDocument(const std::vector<unsigned char>& data,
                      const std::wstring& printerName,
                      const std::wstring& clientIp,
                      std::wstring* errorText) {
    if (data.size() < 12 || std::memcmp(data.data(), "UNIRAST\0", 8) != 0) {
        if (errorText) *errorText = L"Invalid AirPrint URF header.";
        return false;
    }
    const unsigned long pageCount = ReadBigEndianU32(data, 8);
    if (pageCount == 0 || pageCount > 1000) {
        if (errorText) *errorText = L"Invalid AirPrint URF page count.";
        return false;
    }

    HDC printerDc = ::CreateDCW(L"WINSPOOL", printerName.c_str(), nullptr, nullptr);
    if (!printerDc) {
        if (errorText) *errorText = L"Unable to open the selected printer.";
        return false;
    }
    DOCINFOW docInfo{};
    docInfo.cbSize = sizeof(docInfo);
    const std::wstring docName = BuildPrintJobName(clientIp, L"PrtEasyServer AirPrint Job");
    docInfo.lpszDocName = docName.c_str();
    if (::StartDocW(printerDc, &docInfo) <= 0) {
        ::DeleteDC(printerDc);
        if (errorText) *errorText = L"Unable to start the AirPrint document.";
        return false;
    }

    bool ok = true;
    std::size_t offset = 12;
    for (unsigned long page = 0; page < pageCount && ok; ++page) {
        if (offset + 32 > data.size()) { ok = false; break; }
        const unsigned int bitsPerPixel = data[offset];
        const unsigned long width = ReadBigEndianU32(data, offset + 12);
        const unsigned long height = ReadBigEndianU32(data, offset + 16);
        offset += 32;
        const std::size_t bytesPerPixel = bitsPerPixel / 8;
        if ((bitsPerPixel != 8 && bitsPerPixel != 24 && bitsPerPixel != 32) ||
            width == 0 || height == 0 || width > 20000 || height > 20000) {
            ok = false;
            break;
        }
        const std::size_t rowBytes = static_cast<std::size_t>(width) * bytesPerPixel;
        if (rowBytes > kMaxHttpRequestBytes || height > kMaxHttpRequestBytes / rowBytes) { ok = false; break; }
        std::vector<unsigned char> pixels(rowBytes * height);
        unsigned long row = 0;
        while (row < height && ok) {
            if (offset >= data.size()) { ok = false; break; }
            const unsigned int lineCopies = static_cast<unsigned int>(data[offset++]) + 1;
            std::vector<unsigned char> line(rowBytes, 0xFF);
            std::size_t column = 0;
            while (column < rowBytes && ok) {
                if (offset >= data.size()) { ok = false; break; }
                const unsigned int control = data[offset++];
                if (control <= 127) {
                    if (offset + bytesPerPixel > data.size()) { ok = false; break; }
                    const unsigned int count = control + 1;
                    for (unsigned int i = 0; i < count && column < rowBytes; ++i) {
                        for (std::size_t b = 0; b < bytesPerPixel && column < rowBytes; ++b) {
                            line[column++] = data[offset + bytesPerPixel - b - 1];
                        }
                    }
                    offset += bytesPerPixel;
                } else if (control == 128) {
                    column = rowBytes;
                } else {
                    const std::size_t count = 257 - control;
                    const std::size_t length = count * bytesPerPixel;
                    if (offset + length > data.size()) { ok = false; break; }
                    for (std::size_t i = 0; i < length && column < rowBytes; i += bytesPerPixel) {
                        for (std::size_t b = 0; b < bytesPerPixel && column < rowBytes; ++b) {
                            line[column++] = data[offset + i + bytesPerPixel - b - 1];
                        }
                    }
                    offset += length;
                }
            }
            for (unsigned int copy = 0; copy < lineCopies && row < height; ++copy, ++row) {
                std::memcpy(pixels.data() + static_cast<std::size_t>(row) * rowBytes, line.data(), rowBytes);
            }
        }
        if (!ok || ::StartPage(printerDc) <= 0) { ok = false; break; }

        const std::size_t dibStride = (static_cast<std::size_t>(width) * 3 + 3) & ~std::size_t(3);
        std::vector<unsigned char> dib(dibStride * height, 0xFF);
        for (unsigned long y = 0; y < height; ++y) {
            const unsigned char* source = pixels.data() + static_cast<std::size_t>(y) * rowBytes;
            unsigned char* target = dib.data() + static_cast<std::size_t>(y) * dibStride;
            for (unsigned long x = 0; x < width; ++x) {
                if (bitsPerPixel == 8) {
                    target[x * 3] = target[x * 3 + 1] = target[x * 3 + 2] = source[x];
                } else {
                    target[x * 3] = source[x * bytesPerPixel + 2];
                    target[x * 3 + 1] = source[x * bytesPerPixel + 1];
                    target[x * 3 + 2] = source[x * bytesPerPixel];
                }
            }
        }
        BITMAPINFO bitmapInfo{};
        bitmapInfo.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bitmapInfo.bmiHeader.biWidth = static_cast<LONG>(width);
        bitmapInfo.bmiHeader.biHeight = -static_cast<LONG>(height);
        bitmapInfo.bmiHeader.biPlanes = 1;
        bitmapInfo.bmiHeader.biBitCount = 24;
        bitmapInfo.bmiHeader.biCompression = BI_RGB;
        const int pageWidth = ::GetDeviceCaps(printerDc, HORZRES);
        const int pageHeight = ::GetDeviceCaps(printerDc, VERTRES);
        const double scale = std::min(static_cast<double>(pageWidth) / width,
                                      static_cast<double>(pageHeight) / height);
        const int drawWidth = static_cast<int>(width * scale);
        const int drawHeight = static_cast<int>(height * scale);
        ok = ::StretchDIBits(printerDc, (pageWidth - drawWidth) / 2, (pageHeight - drawHeight) / 2,
                             drawWidth, drawHeight, 0, 0, static_cast<int>(width), static_cast<int>(height),
                             dib.data(), &bitmapInfo, DIB_RGB_COLORS, SRCCOPY) != GDI_ERROR;
        ::EndPage(printerDc);
    }
    if (ok) ::EndDoc(printerDc); else ::AbortDoc(printerDc);
    ::DeleteDC(printerDc);
    if (!ok && errorText) *errorText = L"Unable to decode or print the AirPrint URF document.";
    return ok;
}

bool IsWindowsInfDirectory(const std::wstring& folderPath) {
    return NormalizePathForCompare(folderPath) == NormalizePathForCompare(JoinPath(GetWindowsDirectoryPath(), L"INF"));
}

bool IsDriverStoreDirectory(const std::wstring& folderPath) {
    const std::wstring driverStoreRoot = JoinPath(JoinPath(JoinPath(GetWindowsDirectoryPath(), L"System32"), L"DriverStore"), L"FileRepository");
    return PathStartsWith(folderPath, driverStoreRoot);
}

std::wstring GetDriverStoreRoot() {
    return JoinPath(JoinPath(JoinPath(GetWindowsDirectoryPath(), L"System32"), L"DriverStore"), L"FileRepository");
}

std::wstring ReadTextFileForSearch(const std::wstring& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input.is_open()) {
        return std::wstring();
    }

    std::string data((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    if (data.empty()) {
        return std::wstring();
    }

    if (data.size() >= 2) {
        const unsigned char b0 = static_cast<unsigned char>(data[0]);
        const unsigned char b1 = static_cast<unsigned char>(data[1]);
        if (b0 == 0xFF && b1 == 0xFE) {
            return std::wstring(reinterpret_cast<const wchar_t*>(data.data() + 2),
                                reinterpret_cast<const wchar_t*>(data.data() + data.size()));
        }
    }

    if (data.size() >= 3 &&
        static_cast<unsigned char>(data[0]) == 0xEF &&
        static_cast<unsigned char>(data[1]) == 0xBB &&
        static_cast<unsigned char>(data[2]) == 0xBF) {
        return Utf8ToWide(data.substr(3));
    }

    const int utf8Len = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, data.c_str(), static_cast<int>(data.size()), nullptr, 0);
    if (utf8Len > 0) {
        std::wstring wide(static_cast<std::size_t>(utf8Len), L'\0');
        ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, data.c_str(), static_cast<int>(data.size()), &wide[0], utf8Len);
        return wide;
    }

    const int acpLen = ::MultiByteToWideChar(CP_ACP, 0, data.c_str(), static_cast<int>(data.size()), nullptr, 0);
    if (acpLen > 0) {
        std::wstring wide(static_cast<std::size_t>(acpLen), L'\0');
        ::MultiByteToWideChar(CP_ACP, 0, data.c_str(), static_cast<int>(data.size()), &wide[0], acpLen);
        return wide;
    }

    return std::wstring();
}

std::vector<std::wstring> BuildSearchTokens(const std::wstring& value) {
    std::vector<std::wstring> tokens;
    std::wstring current;

    for (wchar_t ch : ToLowerCopy(value)) {
        if ((ch >= L'a' && ch <= L'z') || (ch >= L'0' && ch <= L'9')) {
            current.push_back(ch);
        } else if (!current.empty()) {
            if (current.size() >= 3) {
                tokens.push_back(current);
            }
            current.clear();
        }
    }

    if (!current.empty() && current.size() >= 3) {
        tokens.push_back(current);
    }

    return tokens;
}

std::vector<std::wstring> BuildFileHintsFromPaths(const std::vector<std::wstring>& files) {
    std::vector<std::wstring> hints;
    for (const std::wstring& path : files) {
        const std::size_t sep = path.find_last_of(L"\\/");
        std::wstring base = sep == std::wstring::npos ? path : path.substr(sep + 1);
        base = ToLowerCopy(Trim(base));
        if (!base.empty() && std::find(hints.begin(), hints.end(), base) == hints.end()) {
            hints.push_back(base);
        }
    }
    return hints;
}

int ScoreDriverInfText(const std::wstring& infTextLower, const std::wstring& driverName, const std::vector<std::wstring>& fileHints) {
    int score = 0;
    const std::wstring driverLower = ToLowerCopy(Trim(driverName));
    if (!driverLower.empty() && infTextLower.find(driverLower) != std::wstring::npos) {
        score += 100;
    } else {
        const std::vector<std::wstring> tokens = BuildSearchTokens(driverLower);
        int matchedTokens = 0;
        for (const std::wstring& token : tokens) {
            if (infTextLower.find(token) != std::wstring::npos) {
                ++matchedTokens;
            }
        }
        if (!tokens.empty()) {
            if (matchedTokens == static_cast<int>(tokens.size())) {
                score += matchedTokens * 10;
            } else if (matchedTokens >= std::max(2, static_cast<int>(tokens.size() / 2))) {
                score += matchedTokens * 4;
            }
        }
    }

    for (const std::wstring& hint : fileHints) {
        if (!hint.empty() && infTextLower.find(hint) != std::wstring::npos) {
            score += 35;
        }
    }

    return score;
}

bool FindBestDriverStorePackage(const std::wstring& driverName,
                                const std::vector<std::wstring>& fileHints,
                                std::wstring* bestFolder,
                                std::wstring* bestInfPath) {
    const std::wstring driverStoreRoot = GetDriverStoreRoot();
    if (!DirectoryExists(driverStoreRoot)) {
        return false;
    }

    int bestScore = 0;
    std::wstring chosenFolder;
    std::wstring chosenInfPath;

    const std::vector<std::wstring> files = EnumerateFilesRecursive(driverStoreRoot);
    for (const std::wstring& path : files) {
        const std::wstring lower = ToLowerCopy(path);
        if (lower.size() < 4 || lower.substr(lower.size() - 4) != L".inf") {
            continue;
        }

        const std::wstring text = ReadTextFileForSearch(path);
        if (text.empty()) {
            continue;
        }

        const int score = ScoreDriverInfText(ToLowerCopy(text), driverName, fileHints);
        if (score <= 0) {
            continue;
        }

        const std::wstring folder = path.substr(0, path.find_last_of(L"\\/"));
        if (score > bestScore ||
            (score == bestScore && folder.size() < chosenFolder.size()) ||
            (score == bestScore && chosenFolder.empty())) {
            bestScore = score;
            chosenFolder = folder;
            chosenInfPath = path;
        }
    }

    if (bestScore <= 0 || chosenFolder.empty()) {
        return false;
    }

    if (bestFolder) {
        *bestFolder = chosenFolder;
    }
    if (bestInfPath) {
        *bestInfPath = chosenInfPath;
    }
    return true;
}

}  // namespace

PrinterServer::PrinterServer(std::function<void(const std::wstring&)> logCallback)
    : logCallback_(std::move(logCallback)),
      config_(configStore_.Load()) {
    WSADATA wsaData{};
    ::WSAStartup(MAKEWORD(2, 2), &wsaData);
    Gdiplus::GdiplusStartupInput gdiplusInput;
    Gdiplus::GdiplusStartup(&gdiplusToken_, &gdiplusInput, nullptr);
}

PrinterServer::~PrinterServer() {
    Stop();
    if (gdiplusToken_ != 0) {
        Gdiplus::GdiplusShutdown(gdiplusToken_);
    }
    ::WSACleanup();
}

bool PrinterServer::RegisterClientSocket(SOCKET socketHandle) {
    std::lock_guard<std::mutex> lock(clientsMutex_);
    if (stopRequested_ || clientSockets_.size() >= kMaxConcurrentClients) {
        return false;
    }
    clientSockets_.insert(socketHandle);
    return true;
}

void PrinterServer::ReleaseClientSocket(SOCKET socketHandle) {
    ::shutdown(socketHandle, SD_BOTH);
    ::closesocket(socketHandle);
    {
        std::lock_guard<std::mutex> lock(clientsMutex_);
        clientSockets_.erase(socketHandle);
    }
    clientsStopped_.notify_all();
}

AppConfig PrinterServer::GetConfigCopy() const {
    std::lock_guard<std::mutex> lock(configMutex_);
    return config_;
}

void PrinterServer::UpdateConfig(const AppConfig& config) {
    std::lock_guard<std::mutex> lock(configMutex_);
    config_ = config;
}

bool PrinterServer::SaveConfig() {
    std::lock_guard<std::mutex> lock(configMutex_);
    return configStore_.Save(config_);
}

std::wstring PrinterServer::GetConfigPath() const {
    return configStore_.GetConfigPath();
}

void PrinterServer::Log(const std::wstring& message) const {
    const std::wstring full = L"[" + CurrentTimestamp() + L"] " + message;
    if (logCallback_) {
        logCallback_(full);
    }
}

std::wstring PrinterServer::UiText(const std::wstring& english, const std::wstring& traditionalChinese) const {
    std::lock_guard<std::mutex> lock(configMutex_);
    const std::wstring language = ToLowerCopy(Trim(config_.language));
    return (language == L"tw" || language == L"zh-tw") ? traditionalChinese : english;
}

std::vector<PrinterConfigEntry> PrinterServer::GetActivePrinters() const {
    std::lock_guard<std::mutex> lock(configMutex_);
    std::vector<PrinterConfigEntry> active;
    for (const PrinterConfigEntry& entry : config_.printers) {
        PrinterConfigEntry cleaned = entry;
        cleaned.printerName = Trim(cleaned.printerName);
        if (!cleaned.printerName.empty() && cleaned.port > 0 && cleaned.port <= 65535) {
            active.push_back(cleaned);
        }
    }
    return active;
}

int PrinterServer::GetWebPort() const {
    std::lock_guard<std::mutex> lock(configMutex_);
    if (config_.webPort <= 0 || config_.webPort > 65535) {
        return 80;
    }
    return config_.webPort;
}

std::vector<std::wstring> PrinterServer::EnumerateInstalledPrinters() const {
    DWORD needed = 0;
    DWORD returned = 0;
    ::EnumPrintersW(PRINTER_ENUM_LOCAL | PRINTER_ENUM_CONNECTIONS, nullptr, 4, nullptr, 0, &needed, &returned);
    if (needed == 0) {
        return {};
    }

    std::vector<unsigned char> buffer(needed);
    if (!::EnumPrintersW(PRINTER_ENUM_LOCAL | PRINTER_ENUM_CONNECTIONS, nullptr, 4, buffer.data(), needed, &needed, &returned)) {
        return {};
    }

    PRINTER_INFO_4W* printers = reinterpret_cast<PRINTER_INFO_4W*>(buffer.data());
    std::vector<std::wstring> names;
    for (DWORD i = 0; i < returned; ++i) {
        if (printers[i].pPrinterName != nullptr) {
            names.push_back(printers[i].pPrinterName);
        }
    }
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return names;
}

PrinterDetails PrinterServer::QueryPrinterDetails(const std::wstring& printerName) const {
    PrinterDetails details;
    details.printerName = printerName;
    details.driverName = printerName;

    HANDLE printerHandle = nullptr;
    if (!::OpenPrinterW(const_cast<LPWSTR>(printerName.c_str()), &printerHandle, nullptr)) {
        return details;
    }

    DWORD needed = 0;
    ::GetPrinterW(printerHandle, 2, nullptr, 0, &needed);
    if (needed > 0) {
        std::vector<unsigned char> buffer(needed);
        if (::GetPrinterW(printerHandle, 2, buffer.data(), needed, &needed)) {
            PRINTER_INFO_2W* info = reinterpret_cast<PRINTER_INFO_2W*>(buffer.data());
            if (info->pPrinterName) {
                details.printerName = info->pPrinterName;
            }
            if (info->pDriverName) {
                details.driverName = info->pDriverName;
            }
            if (info->pPortName) {
                details.printerPortName = info->pPortName;
            }
            if (info->pPrintProcessor) {
                details.printProcessorName = info->pPrintProcessor;
            }
            if (info->pDatatype) {
                details.defaultDatatype = info->pDatatype;
            }
        }
    }

    ::ClosePrinter(printerHandle);
    return details;
}

std::vector<std::wstring> PrinterServer::EnumeratePrinterDatatypes(const std::wstring& printerName) const {
    const PrinterDetails details = QueryPrinterDetails(printerName);
    const std::wstring printProcessor = Trim(details.printProcessorName);
    if (printProcessor.empty()) {
        return {};
    }

    DWORD needed = 0;
    DWORD returned = 0;
    ::EnumPrintProcessorDatatypesW(nullptr, const_cast<LPWSTR>(printProcessor.c_str()), 1, nullptr, 0, &needed, &returned);
    if (needed == 0) {
        return {};
    }

    std::vector<unsigned char> buffer(needed);
    if (!::EnumPrintProcessorDatatypesW(nullptr,
                                        const_cast<LPWSTR>(printProcessor.c_str()),
                                        1,
                                        buffer.data(),
                                        needed,
                                        &needed,
                                        &returned)) {
        return {};
    }

    DATATYPES_INFO_1W* entries = reinterpret_cast<DATATYPES_INFO_1W*>(buffer.data());
    std::vector<std::wstring> datatypes;
    datatypes.reserve(returned);
    for (DWORD i = 0; i < returned; ++i) {
        if (entries[i].pName != nullptr) {
            const std::wstring datatype = Trim(entries[i].pName);
            if (!datatype.empty()) {
                datatypes.push_back(datatype);
            }
        }
    }
    return datatypes;
}

std::vector<WebPrinterEntry> PrinterServer::BuildWebEntries() const {
    std::vector<PrinterConfigEntry> printers = GetActivePrinters();
    const std::wstring hostName = GetComputerNameShort();
    const std::wstring hostIp = GetLocalIPv4Address();
    std::vector<WebPrinterEntry> entries;

    for (std::size_t i = 0; i < printers.size(); ++i) {
        const PrinterConfigEntry& printer = printers[i];
        const PrinterDetails details = QueryPrinterDetails(printer.printerName);

        WebPrinterEntry entry;
        entry.index = static_cast<int>(i + 1);
        entry.printerName = details.printerName.empty() ? printer.printerName : details.printerName;
        entry.driverName = details.driverName.empty() ? printer.printerName : details.driverName;
        entry.hostName = hostName;
        entry.hostIp = hostIp;
        entry.port = printer.port;
        entry.tcpPortName = MakeTcpPortName(hostName, printer.port);
        entry.driverArchiveName = SanitizeFileName(entry.driverName) + L".zip";
        entry.driverArchivePath = JoinPath(GetModuleDirectory(), entry.driverArchiveName);
        entries.push_back(entry);
    }

    return entries;
}

bool PrinterServer::EnsureFirewallPortRule(int port, const std::wstring& ruleName) const {
    if (port <= 0 || port > 65535) {
        return false;
    }

    std::wstring deleteCommand = L"netsh advfirewall firewall delete rule name=\"";
    deleteCommand += ruleName;
    deleteCommand += L"\" protocol=TCP localport=";
    deleteCommand += std::to_wstring(port);
    DWORD deleteExitCode = 0;
    RunHiddenProcess(deleteCommand, &deleteExitCode, nullptr);

    std::wstring command = L"netsh advfirewall firewall add rule name=\"";
    command += ruleName;
    command += L"\" dir=in action=allow protocol=TCP localport=";
    command += std::to_wstring(port);
    command += L" profile=private";

    DWORD exitCode = 0;
    std::wstring output;
    const bool ok = RunHiddenProcess(command, &exitCode, &output) && exitCode == 0;
    if (ok) {
        Log(FormatString(UiText(L"Firewall rule ready: %s (TCP %d)",
                                L"已建立防火牆規則: %s (TCP %d)").c_str(),
                         ruleName.c_str(), port));
    } else {
        const std::wstring reason = Trim(output).empty() ? FormatLastErrorMessage() : Trim(output);
        Log(FormatString(UiText(L"Firewall rule failed: %s (TCP %d) - %s",
                                L"建立防火牆規則失敗: %s (TCP %d) - %s").c_str(),
                         ruleName.c_str(), port, reason.c_str()));
    }
    return ok;
}

void PrinterServer::EnsureFirewallRules() const {
    if (!IsRunningAsAdmin()) {
        Log(UiText(L"Firewall rule setup skipped because administrator privileges are required.",
                   L"略過建立防火牆規則，需系統管理員權限。"));
        return;
    }

    const std::vector<PrinterConfigEntry> printers = GetActivePrinters();
    for (const PrinterConfigEntry& printer : printers) {
        EnsureFirewallPortRule(printer.port, FormatString(L"%s RAW %d", kAppDisplayName, printer.port));
    }
    EnsureFirewallPortRule(GetWebPort(), FormatString(L"%s WEB %d", kAppDisplayName, GetWebPort()));
    DWORD exitCode = 0;
    RunHiddenProcess(L"netsh advfirewall firewall delete rule name=\"PrtEasyServer mDNS\" protocol=UDP localport=5353", &exitCode, nullptr);
    if (GetConfigCopy().mobilePrintEnabled) {
        RunHiddenProcess(L"netsh advfirewall firewall add rule name=\"PrtEasyServer mDNS\" dir=in action=allow protocol=UDP localport=5353 profile=private", &exitCode, nullptr);
    }
}

bool PrinterServer::Start() {
    if (running_) {
        Log(UiText(L"Server is already running.", L"伺服器已在運行中。"));
        return false;
    }

    const std::vector<PrinterConfigEntry> printers = GetActivePrinters();
    if (printers.empty()) {
        Log(UiText(L"No configured printer entries.", L"目前沒有有效的印表機設定。"));
        return false;
    }

    std::vector<int> ports;
    ports.reserve(printers.size());
    for (const PrinterConfigEntry& printer : printers) {
        if (std::find(ports.begin(), ports.end(), printer.port) != ports.end()) {
            Log(UiText(L"Duplicate RAW ports found in configuration.",
                       L"印表機設定中的 RAW 連接埠重複。"));
            return false;
        }
        ports.push_back(printer.port);
    }

    const int webPort = GetWebPort();
    if (std::find(ports.begin(), ports.end(), webPort) != ports.end()) {
        Log(UiText(L"Web port conflicts with a printer RAW port.",
                   L"網頁連接埠不可與印表機 RAW 連接埠重複。"));
        return false;
    }

    EnsureFirewallRules();

    std::vector<std::unique_ptr<ListenerContext>> newListeners;
    auto cleanupNewListeners = [&newListeners]() {
        for (std::unique_ptr<ListenerContext>& listener : newListeners) {
            if (listener->socketHandle != INVALID_SOCKET) {
                ::closesocket(listener->socketHandle);
                listener->socketHandle = INVALID_SOCKET;
            }
        }
        newListeners.clear();
    };
    for (const PrinterConfigEntry& printer : printers) {
        std::unique_ptr<ListenerContext> listener(new ListenerContext());
        listener->printer = printer;
        listener->socketHandle = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener->socketHandle == INVALID_SOCKET) {
            Log(UiText(L"Failed to create RAW listener socket.",
                       L"建立 RAW 監聽 socket 失敗。"));
            cleanupNewListeners();
            return false;
        }

        BOOL reuse = TRUE;
        ::setsockopt(listener->socketHandle, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(static_cast<u_short>(printer.port));

        if (::bind(listener->socketHandle, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            Log(FormatString(UiText(L"Failed to bind RAW port %d: %s",
                                    L"綁定 RAW 連接埠 %d 失敗: %s").c_str(),
                             printer.port, FormatLastErrorMessage().c_str()));
            ::closesocket(listener->socketHandle);
            cleanupNewListeners();
            return false;
        }

        if (::listen(listener->socketHandle, SOMAXCONN) != 0) {
            Log(FormatString(UiText(L"Failed to listen on RAW port %d.",
                                    L"無法在 RAW 連接埠 %d 上開始監聽。").c_str(),
                             printer.port));
            ::closesocket(listener->socketHandle);
            cleanupNewListeners();
            return false;
        }

        newListeners.push_back(std::move(listener));
    }

    listeners_ = std::move(newListeners);
    stopRequested_ = false;
    {
        std::lock_guard<std::mutex> lock(mobileJobsMutex_);
        mobileJobs_.clear();
    }
    running_ = true;

    for (std::unique_ptr<ListenerContext>& listener : listeners_) {
        listener->thread = std::thread(&PrinterServer::RawAcceptLoop, this, listener.get());
        Log(FormatString(UiText(L"Listening on RAW %d for printer: %s",
                                L"已開始監聽 RAW %d，印表機: %s").c_str(),
                         listener->printer.port, listener->printer.printerName.c_str()));
    }

    httpSocket_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (httpSocket_ != INVALID_SOCKET) {
        BOOL reuse = TRUE;
        ::setsockopt(httpSocket_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

        sockaddr_in httpAddr{};
        httpAddr.sin_family = AF_INET;
        httpAddr.sin_addr.s_addr = htonl(INADDR_ANY);
        httpAddr.sin_port = htons(static_cast<u_short>(webPort));
        if (::bind(httpSocket_, reinterpret_cast<sockaddr*>(&httpAddr), sizeof(httpAddr)) == 0 && ::listen(httpSocket_, SOMAXCONN) == 0) {
            httpThread_ = std::thread(&PrinterServer::HttpAcceptLoop, this);
            Log(FormatString(UiText(L"Web setup page: %s",
                                    L"網頁設定頁面: %s").c_str(),
                             GetWebUrl().c_str()));
            if (GetConfigCopy().mobilePrintEnabled) {
                mdnsThread_ = std::thread(&PrinterServer::MdnsLoop, this);
            }
        } else {
            Log(FormatString(UiText(L"Web server could not bind to port %d.",
                                    L"網頁伺服器無法綁定到連接埠 %d。").c_str(),
                             webPort));
            ::closesocket(httpSocket_);
            httpSocket_ = INVALID_SOCKET;
        }
    }

    Log(UiText(L"Server started.", L"伺服器已啟動。"));
    StartDriverPackagingThread();
    return true;
}

void PrinterServer::Stop() {
    const bool wasRunning = running_ || !listeners_.empty() || httpSocket_ != INVALID_SOCKET;
    stopRequested_ = true;
    running_ = false;

    if (httpSocket_ != INVALID_SOCKET) {
        ::closesocket(httpSocket_);
        httpSocket_ = INVALID_SOCKET;
    }
    if (httpThread_.joinable()) {
        httpThread_.join();
    }
    if (mdnsThread_.joinable()) {
        mdnsThread_.join();
    }

    for (std::unique_ptr<ListenerContext>& listener : listeners_) {
        if (listener->socketHandle != INVALID_SOCKET) {
            ::closesocket(listener->socketHandle);
            listener->socketHandle = INVALID_SOCKET;
        }
    }
    for (std::unique_ptr<ListenerContext>& listener : listeners_) {
        if (listener->thread.joinable()) {
            listener->thread.join();
        }
    }
    listeners_.clear();

    // 手機或列印用戶端可能保持連線；先中斷它們，避免 detached worker 在物件解構後繼續存取 this。
    {
        std::lock_guard<std::mutex> lock(clientsMutex_);
        for (SOCKET socketHandle : clientSockets_) {
            ::shutdown(socketHandle, SD_BOTH);
        }
    }
    {
        std::unique_lock<std::mutex> lock(clientsMutex_);
        clientsStopped_.wait(lock, [this]() { return clientSockets_.empty(); });
    }

    if (driverThread_.joinable()) {
        driverThread_.join();
    }

    if (wasRunning) {
        Log(UiText(L"Server stopped.", L"伺服器已停止。"));
    }
}

bool PrinterServer::IsRunning() const {
    return running_;
}

std::wstring PrinterServer::GetWebUrl() const {
    const std::wstring ip = GetLocalIPv4Address();
    const int port = GetWebPort();
    if (port == 80) {
        return L"http://" + ip;
    }
    return L"http://" + ip + L":" + std::to_wstring(port);
}

std::wstring PrinterServer::ResolveIncomingDatatype(const std::vector<unsigned char>& data, const std::wstring& printerName) const {
    const std::string payloadDescription = DetectRawDataDescription(data);
    const bool looksLikeEmf = payloadDescription == "EMF";
    const bool looksLikeQpdl =
        payloadDescription.find("QPDL") != std::string::npos ||
        payloadDescription.find("SPL") != std::string::npos;

    const PrinterDetails details = QueryPrinterDetails(printerName);
    const std::wstring defaultDatatype = Trim(details.defaultDatatype);
    const std::vector<std::wstring> supportedDatatypes = EnumeratePrinterDatatypes(printerName);

    if (looksLikeEmf) {
        const std::wstring preferredEmf = FindMatchingDatatype(supportedDatatypes, {defaultDatatype, L"NT EMF 1.008"});
        if (!preferredEmf.empty()) {
            return preferredEmf;
        }
        if (!defaultDatatype.empty()) {
            return defaultDatatype;
        }
        return L"NT EMF 1.008";
    }

    if (!defaultDatatype.empty() && !IsEmfDatatype(defaultDatatype)) {
        const std::wstring preferredDefault = FindMatchingDatatype(supportedDatatypes, {defaultDatatype});
        if (!preferredDefault.empty()) {
            return preferredDefault;
        }
        if (supportedDatatypes.empty()) {
            return defaultDatatype;
        }
    }

    if (looksLikeQpdl) {
        const std::wstring qpdlDatatype = FindMatchingDatatype(
            supportedDatatypes,
            {L"QPDL", L"SPL", L"SPL1", L"SPL2", L"SPLC", L"SPLC1", L"SPLC2", L"SPLC6_ICEBERG"});
        if (!qpdlDatatype.empty()) {
            return qpdlDatatype;
        }
    }

    const std::wstring rawDatatype = FindMatchingDatatype(
        supportedDatatypes,
        {L"RAW", L"RAW [FF appended]", L"RAW [FF APPENDED]"});
    if (!rawDatatype.empty()) {
        return rawDatatype;
    }

    const std::wstring fallbackDatatype = FindFirstNonEmfDatatype(supportedDatatypes);
    if (!fallbackDatatype.empty()) {
        return fallbackDatatype;
    }

    if (!defaultDatatype.empty()) {
        return defaultDatatype;
    }

    return L"RAW";
}

bool PrinterServer::PrinterSupportsDatatype(const std::wstring& printerName, const std::wstring& datatype) const {
    const std::wstring targetDatatype = ToLowerCopy(Trim(datatype));
    if (targetDatatype.empty()) {
        return false;
    }

    const std::vector<std::wstring> supportedDatatypes = EnumeratePrinterDatatypes(printerName);
    for (const std::wstring& supportedDatatype : supportedDatatypes) {
        if (ToLowerCopy(Trim(supportedDatatype)) == targetDatatype) {
            return true;
        }
    }

    return false;
}

bool PrinterServer::PrintRaw(const std::vector<unsigned char>& data,
                             const std::wstring& printerName,
                             const std::wstring& clientIp) const {
    HANDLE printerHandle = nullptr;
    if (!::OpenPrinterW(const_cast<LPWSTR>(printerName.c_str()), &printerHandle, nullptr)) {
        Log(FormatString(UiText(L"OpenPrinter failed for %s: %s",
                                L"\u958b\u555f\u5370\u8868\u6a5f %s \u5931\u6557\uff1a%s").c_str(),
                         printerName.c_str(), FormatLastErrorMessage().c_str()));
        return false;
    }

    const PrinterDetails details = QueryPrinterDetails(printerName);
    const std::string payloadDescription = DetectRawDataDescription(data);
    const std::wstring datatype = ResolveIncomingDatatype(data, printerName);
    Log(FormatString(UiText(L"Selected datatype for %s: %s (payload=%S, processor=%s, default=%s)",
                            L"%s 選擇的資料型別：%s（內容=%S，處理器=%s，預設=%s）").c_str(),
                     printerName.c_str(),
                     datatype.c_str(),
                     payloadDescription.c_str(),
                     details.printProcessorName.c_str(),
                     details.defaultDatatype.c_str()));

    DOC_INFO_1W docInfo{};
    const std::wstring docName = BuildPrintJobName(clientIp,
        datatype == L"NT EMF 1.008" ? L"PrtEasyServer EMF Job" : L"PrtEasyServer RAW Job");
    docInfo.pDocName = const_cast<LPWSTR>(docName.c_str());
    docInfo.pDatatype = const_cast<LPWSTR>(datatype.c_str());

    DWORD jobId = ::StartDocPrinterW(printerHandle, 1, reinterpret_cast<LPBYTE>(&docInfo));
    if (jobId == 0) {
        Log(FormatString(UiText(L"StartDocPrinter failed for %s: %s",
                                L"\u958b\u59cb\u5217\u5370\u5de5\u4f5c %s \u5931\u6557\uff1a%s").c_str(),
                         printerName.c_str(), FormatLastErrorMessage().c_str()));
        ::ClosePrinter(printerHandle);
        return false;
    }

    if (!::StartPagePrinter(printerHandle)) {
        Log(FormatString(UiText(L"StartPagePrinter failed for %s: %s",
                                L"\u958b\u59cb\u5217\u5370\u9801\u9762 %s \u5931\u6557\uff1a%s").c_str(),
                         printerName.c_str(), FormatLastErrorMessage().c_str()));
        ::EndDocPrinter(printerHandle);
        ::ClosePrinter(printerHandle);
        return false;
    }

    std::size_t totalWritten = 0;
    BOOL ok = TRUE;
    while (totalWritten < data.size()) {
        const DWORD requested = static_cast<DWORD>(std::min<std::size_t>(data.size() - totalWritten, MAXDWORD));
        DWORD written = 0;
        ok = ::WritePrinter(printerHandle,
                            const_cast<unsigned char*>(data.data() + totalWritten),
                            requested, &written);
        if (!ok || written == 0) { ok = FALSE; break; }
        totalWritten += written;
    }

    ::EndPagePrinter(printerHandle);
    ::EndDocPrinter(printerHandle);
    ::ClosePrinter(printerHandle);

    if (!ok) {
        Log(FormatString(UiText(L"WritePrinter failed for %s: %s",
                                L"\u5beb\u5165\u5370\u8868\u6a5f %s \u5931\u6557\uff1a%s").c_str(),
                         printerName.c_str(), FormatLastErrorMessage().c_str()));
        return false;
    }

    Log(FormatString(UiText(L"Sent %lu bytes to printer: %s (%s)",
                            L"\u5df2\u50b3\u9001 %lu \u4f4d\u5143\u7d44\u5230\u5370\u8868\u6a5f\uff1a%s (%s)").c_str(),
                     static_cast<unsigned long>(totalWritten), printerName.c_str(), datatype.c_str()));
    return true;
}

bool PrinterServer::PrintMobileDocument(const std::vector<unsigned char>& data,
                                        const std::string& documentFormat,
                                        const std::wstring& printerName,
                                        const std::wstring& clientIp,
                                        std::wstring* errorText) const {
    const bool isPdf = documentFormat == "application/pdf";
    const bool isJpeg = documentFormat == "image/jpeg";
    const bool isPng = documentFormat == "image/png";
    const bool isUrf = documentFormat == "image/urf";
    if (!isPdf && !isJpeg && !isPng && !isUrf) {
        if (errorText) *errorText = L"Unsupported mobile document format.";
        return false;
    }

    if (isUrf) {
        // iPadOS 預設傳送 Apple Raster；直接解碼到 Windows 印表機，避免只公告卻無法列印。
        return PrintUrfDocument(data, printerName, clientIp, errorText);
    }

    wchar_t tempFolder[MAX_PATH] = {};
    wchar_t tempName[MAX_PATH] = {};
    if (::GetTempPathW(_countof(tempFolder), tempFolder) == 0 ||
        ::GetTempFileNameW(tempFolder, L"PES", 0, tempName) == 0) {
        if (errorText) *errorText = L"Unable to create a temporary print file.";
        return false;
    }
    const std::wstring extension = isPdf ? L".pdf" : (isJpeg ? L".jpg" : L".png");
    std::wstring documentPath = std::wstring(tempName) + extension;
    if (isPdf) {
        // The external PDF viewer controls its spool title. If it uses the
        // temporary filename, the IP prefix remains visible in the queue.
        const std::wstring path(tempName);
        const std::size_t separator = path.find_last_of(L"\\/");
        if (separator != std::wstring::npos) {
            const std::wstring ipPath = path.substr(0, separator + 1) +
                clientIp + L" - " + path.substr(separator + 1) + extension;
            if (ipPath.size() < MAX_PATH) {
                documentPath = ipPath;
            }
        }
    }
    ::DeleteFileW(tempName);
    if (!WriteUtf8File(documentPath,
                       std::string(reinterpret_cast<const char*>(data.data()), data.size()), false)) {
        if (errorText) *errorText = L"Unable to save the temporary print file.";
        return false;
    }

    bool printed = false;
    if (isPdf) {
        // Windows 本身沒有通用 PDF rasterizer；使用系統註冊的 PDF 閱讀器執行 printto。
        const std::wstring parameters = L"\"" + printerName + L"\"";
        SHELLEXECUTEINFOW execute{};
        execute.cbSize = sizeof(execute);
        execute.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
        execute.lpVerb = L"printto";
        execute.lpFile = documentPath.c_str();
        execute.lpParameters = parameters.c_str();
        execute.nShow = SW_HIDE;
        if (::ShellExecuteExW(&execute)) {
            printed = true;
            if (execute.hProcess != nullptr) {
                ::WaitForSingleObject(execute.hProcess, 120000);
                ::CloseHandle(execute.hProcess);
            }
        } else if (errorText) {
            *errorText = L"The installed PDF application does not support printto: " + FormatLastErrorMessage();
        }
    } else {
        Gdiplus::Image image(documentPath.c_str());
        HDC printerDc = ::CreateDCW(L"WINSPOOL", printerName.c_str(), nullptr, nullptr);
        if (image.GetLastStatus() == Gdiplus::Ok && printerDc != nullptr) {
            DOCINFOW docInfo{};
            docInfo.cbSize = sizeof(docInfo);
            const std::wstring docName = BuildPrintJobName(clientIp, L"PrtEasyServer Mobile Job");
            docInfo.lpszDocName = docName.c_str();
            const int documentId = ::StartDocW(printerDc, &docInfo);
            if (documentId > 0) {
                const int pageId = ::StartPage(printerDc);
                if (pageId > 0) {
                    const int pageWidth = ::GetDeviceCaps(printerDc, HORZRES);
                    const int pageHeight = ::GetDeviceCaps(printerDc, VERTRES);
                    const UINT imageWidth = image.GetWidth();
                    const UINT imageHeight = image.GetHeight();
                    if (imageWidth > 0 && imageHeight > 0) {
                        const double scale = std::min(static_cast<double>(pageWidth) / imageWidth,
                                                      static_cast<double>(pageHeight) / imageHeight);
                        const int width = static_cast<int>(imageWidth * scale);
                        const int height = static_cast<int>(imageHeight * scale);
                        const int left = (pageWidth - width) / 2;
                        const int top = (pageHeight - height) / 2;
                        Gdiplus::Graphics graphics(printerDc);
                        printed = graphics.DrawImage(&image, left, top, width, height) == Gdiplus::Ok;
                    }
                    ::EndPage(printerDc);
                }
                ::EndDoc(printerDc);
            }
            ::DeleteDC(printerDc);
        }
        if (!printed && errorText) *errorText = L"Windows could not render the image to the selected printer.";
    }

    ::DeleteFileW(documentPath.c_str());
    return printed;
}

void PrinterServer::RawAcceptLoop(ListenerContext* listener) {
    while (!stopRequested_) {
        sockaddr_in clientAddr{};
        int clientLen = sizeof(clientAddr);
        SOCKET clientSocket = ::accept(listener->socketHandle, reinterpret_cast<sockaddr*>(&clientAddr), &clientLen);
        if (clientSocket == INVALID_SOCKET) {
            if (!stopRequested_) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            continue;
        }

        DWORD timeout = kClientTimeoutMs;
        ::setsockopt(clientSocket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
        ::setsockopt(clientSocket, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
        if (!RegisterClientSocket(clientSocket)) {
            ::closesocket(clientSocket);
            continue;
        }
        std::thread([this, clientSocket, clientAddr, printer = listener->printer]() {
            HandleRawClient(clientSocket, clientAddr, printer);
            ReleaseClientSocket(clientSocket);
        }).detach();
    }
}

void PrinterServer::HandleRawClient(SOCKET clientSocket, sockaddr_in clientAddress, PrinterConfigEntry printer) {
    const std::wstring clientLabel = ClientIpLabel(clientAddress);
    Log(FormatString(UiText(L"Client connected: %s -> %s:%d",
                            L"\u7528\u6236\u7aef\u5df2\u9023\u7dda\uff1a%s -> %s:%d").c_str(),
                     clientLabel.c_str(),
                     printer.printerName.c_str(),
                     printer.port));

    std::vector<unsigned char> data;
    data.reserve(65536);
    unsigned char buffer[8192] = {};
    while (true) {
        const int received = ::recv(clientSocket, reinterpret_cast<char*>(buffer), sizeof(buffer), 0);
        if (received <= 0) {
            break;
        }
        if (data.size() + static_cast<std::size_t>(received) > kMaxRawJobBytes) {
            Log(UiText(L"RAW print job rejected because it exceeded 256 MB.",
                       L"RAW 列印工作超過 256 MB，已拒絕接收。"));
            return;
        }
        data.insert(data.end(), buffer, buffer + received);
    }

    if (data.empty()) {
        Log(FormatString(UiText(L"Connection closed with no data from %s.",
                                L"\u4f86\u81ea %s \u7684\u9023\u7dda\u672a\u50b3\u9001\u8cc7\u6599\u5c31\u5df2\u95dc\u9589\u3002").c_str(),
                         clientLabel.c_str()));
        return;
    }

    Log(FormatString(UiText(L"Received %u bytes (%S) for printer %s.",
                            L"\u5df2\u63a5\u6536 %u \u4f4d\u5143\u7d44\uff08%S\uff09\uff0c\u76ee\u6a19\u5370\u8868\u6a5f\uff1a%s\u3002").c_str(),
                     static_cast<unsigned int>(data.size()),
                     DetectRawDataDescription(data).c_str(),
                     printer.printerName.c_str()));

    PrintRaw(data, printer.printerName, clientLabel);
}

void PrinterServer::SendHttpResponse(SOCKET clientSocket,
                                     int statusCode,
                                     const std::string& statusText,
                                     const std::string& contentType,
                                     const std::string& body,
                                     const std::vector<std::pair<std::string, std::string>>& extraHeaders) const {
    std::ostringstream headers;
    headers << "HTTP/1.1 " << statusCode << ' ' << statusText << "\r\n";
    headers << BuildHttpHeaderLine("Content-Type", contentType);
    headers << BuildHttpHeaderLine("Content-Length", std::to_string(body.size()));
    headers << BuildHttpHeaderLine("Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
    headers << BuildHttpHeaderLine("Pragma", "no-cache");
    headers << BuildHttpHeaderLine("Expires", "0");
    headers << BuildHttpHeaderLine("Connection", "close");
    for (const auto& header : extraHeaders) {
        headers << BuildHttpHeaderLine(header.first, header.second);
    }
    headers << "\r\n";
    const std::string headerText = headers.str();
    SendAll(clientSocket, headerText.data(), headerText.size());
    SendAll(clientSocket, body.data(), body.size());
}

void PrinterServer::SendHttpFile(SOCKET clientSocket,
                                 const std::wstring& path,
                                 const std::string& contentType,
                                 const std::string& downloadName) const {
    std::ifstream input(path, std::ios::binary);
    if (!input.is_open()) {
        SendHttpResponse(clientSocket, 404, "Not Found", "text/plain; charset=utf-8", "Not found");
        return;
    }

    std::string data((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    std::vector<std::pair<std::string, std::string>> headers;
    headers.push_back({"Content-Disposition", "attachment; filename=\"" + MakeAsciiDownloadName(Utf8ToWide(downloadName)) +
                                              "\"; filename*=UTF-8''" + UrlEncode(downloadName)});
    SendHttpResponse(clientSocket, 200, "OK", contentType, data, headers);
}

void PrinterServer::HttpAcceptLoop() {
    while (!stopRequested_ && httpSocket_ != INVALID_SOCKET) {
        sockaddr_in clientAddr{};
        int clientLen = sizeof(clientAddr);
        SOCKET clientSocket = ::accept(httpSocket_, reinterpret_cast<sockaddr*>(&clientAddr), &clientLen);
        if (clientSocket == INVALID_SOCKET) {
            if (!stopRequested_) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            continue;
        }
        DWORD timeout = kClientTimeoutMs;
        ::setsockopt(clientSocket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
        ::setsockopt(clientSocket, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
        if (!RegisterClientSocket(clientSocket)) {
            ::closesocket(clientSocket);
            continue;
        }
        std::thread([this, clientSocket, clientAddr]() {
            HandleHttpClient(clientSocket, clientAddr);
            ReleaseClientSocket(clientSocket);
        }).detach();
    }
}

void PrinterServer::MdnsLoop() {
    SOCKET socketHandle = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (socketHandle == INVALID_SOCKET) {
        Log(UiText(L"AirPrint discovery could not create the mDNS socket.",
                   L"AirPrint 探索無法建立 mDNS socket。"));
        return;
    }
    // This worker owns its socket. Stop() sets stopRequested_ and joins
    // the worker instead of closing its handle from another thread.
    struct SocketCloser {
        SOCKET handle;
        ~SocketCloser() { ::closesocket(handle); }
    } closer{socketHandle};
    BOOL reuse = TRUE;
    ::setsockopt(socketHandle, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    // Keep Windows multicast loopback enabled: disabling it on a receiving
    // socket also suppresses legitimate local queriers. ParseQuery rejects
    // every response, so self-loop and cross-host feedback are both broken.
    DWORD ttl = 255;
    ::setsockopt(socketHandle, IPPROTO_IP, IP_MULTICAST_TTL,
                 reinterpret_cast<const char*>(&ttl), sizeof(ttl));
    DWORD receiveTimeout = 1000;
    if (::setsockopt(socketHandle, SOL_SOCKET, SO_RCVTIMEO,
                 reinterpret_cast<const char*>(&receiveTimeout), sizeof(receiveTimeout)) != 0 ||
        ::setsockopt(socketHandle, SOL_SOCKET, SO_SNDTIMEO,
                 reinterpret_cast<const char*>(&receiveTimeout), sizeof(receiveTimeout)) != 0) {
        Log(UiText(L"AirPrint discovery could not set socket timeouts.",
                   L"AirPrint 探索無法設定 socket 逾時。"));
        return;
    }

    sockaddr_in bindAddress{};
    bindAddress.sin_family = AF_INET;
    bindAddress.sin_addr.s_addr = htonl(INADDR_ANY);
    bindAddress.sin_port = htons(5353);
    if (::bind(socketHandle, reinterpret_cast<sockaddr*>(&bindAddress), sizeof(bindAddress)) != 0) {
        Log(UiText(L"AirPrint discovery could not bind UDP port 5353.",
                   L"AirPrint 探索無法綁定 UDP 5353 連接埠。"));
        return;
    }

    std::vector<MdnsInterface> interfaces;
    for (const auto& iface : EnumerateMdnsInterfaces()) {
        ip_mreq membership{};
        ::InetPtonA(AF_INET, "224.0.0.251", &membership.imr_multiaddr);
        membership.imr_interface = iface.address;
        // Only announce and respond on interfaces where the membership succeeded.
        if (::setsockopt(socketHandle, IPPROTO_IP, IP_ADD_MEMBERSHIP,
                         reinterpret_cast<const char*>(&membership), sizeof(membership)) == 0) {
            interfaces.push_back(iface);
        }
    }
    if (interfaces.empty()) {
        Log(UiText(L"AirPrint discovery: no eligible IPv4 multicast interface.",
                   L"AirPrint 探索：沒有可用的 IPv4 多播網路介面。"));
        return; // Local guard closes the socket.
    }

    sockaddr_in multicast{};
    multicast.sin_family = AF_INET;
    multicast.sin_port = htons(5353);
    ::InetPtonA(AF_INET, "224.0.0.251", &multicast.sin_addr);

    mdns::PacketBudget budget;
    using Clock = mdns::PacketBudget::Clock;
    // Global packet cap includes unsolicited announcements, all printers,
    // all interfaces, multicast replies and unicast replies.
    const auto sendPacket = [&](const std::string& packet, const sockaddr_in& target) {
        while (!stopRequested_) {
            if (budget.TryAcquire(Clock::now())) {
                ::sendto(socketHandle, packet.data(), static_cast<int>(packet.size()), 0,
                         reinterpret_cast<const sockaddr*>(&target), sizeof(target));
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    };
    const auto selectInterface = [&](const IN_ADDR& address) {
        return ::setsockopt(socketHandle, IPPROTO_IP, IP_MULTICAST_IF,
                     reinterpret_cast<const char*>(&address), sizeof(address)) == 0;
    };

    const std::vector<WebPrinterEntry> initialEntries = BuildWebEntries();
    for (const auto& iface : interfaces) {
        if (stopRequested_) return;
        if (!selectInterface(iface.address)) continue;
        wchar_t addressText[64] = {};
        if (!::InetNtopW(AF_INET, &iface.address, addressText, _countof(addressText))) continue;
        for (WebPrinterEntry entry : initialEntries) {
            if (stopRequested_) return;
            entry.hostIp = addressText;
            sendPacket(MakeMdnsResponse(entry, GetWebPort(), mdns::kIpp), multicast);
            sendPacket(MakeMdnsResponse(entry, GetWebPort(), mdns::kUniversal), multicast);
        }
    }
    Log(UiText(L"AirPrint and Android IPP discovery is active.",
               L"AirPrint 與 Android IPP 自動探索已啟用。"));

    // Coalesce repeated multicast browse queries for the same service/interface.
    // The key space is bounded to the joined interfaces and four browse services.
    std::map<std::pair<ULONG, std::string>, Clock::time_point> lastBrowse;
    std::mt19937 rng(static_cast<unsigned int>(Clock::now().time_since_epoch().count()));
    std::uniform_int_distribution<int> delayMs(20, 120);
    char buffer[2048] = {};
    while (!stopRequested_) {
        sockaddr_in sender{};
        int senderLength = sizeof(sender);
        const int received = ::recvfrom(socketHandle, buffer, sizeof(buffer), 0,
                                        reinterpret_cast<sockaddr*>(&sender), &senderLength);
        if (received <= 0) {
            if (!stopRequested_) std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }
        if (stopRequested_ || sender.sin_family != AF_INET || sender.sin_port == 0) continue;
        mdns::Query query;
        // Crucial Issue #7 fix: QR=1 and invalid DNS messages are dropped
        // before building any entries or generating any response.
        if (!mdns::ParseQuery(std::string_view(buffer, static_cast<std::size_t>(received)), query)) continue;
        const MdnsInterface* iface = MatchMdnsInterface(interfaces, sender);
        if (!iface) continue; // Link-local only, never fall back to an unrelated NIC.
        wchar_t addressText[64] = {};
        if (!::InetNtopW(AF_INET, &iface->address, addressText, _countof(addressText))) continue;
        const bool legacy = ntohs(sender.sin_port) != 5353;
        // One random delay for the shared multicast responses in this query.
        if (!legacy && std::any_of(query.questions.begin(), query.questions.end(),
                                 [](const mdns::Question& q) { return !q.unicast; })) {
            std::this_thread::sleep_for(std::chrono::milliseconds(delayMs(rng)));
        }
        if (stopRequested_) break;
        std::vector<WebPrinterEntry> entries = BuildWebEntries();
        for (auto& entry : entries) entry.hostIp = addressText;
        for (const auto& question : query.questions) {
            if (stopRequested_) break;
            const bool unicast = legacy || question.unicast;
            if (!unicast) {
                if (!selectInterface(iface->address)) continue;
                if (!question.instance) {
                    const auto key = std::make_pair(iface->address.s_addr, question.service);
                    const auto now = Clock::now();
                    const auto last = lastBrowse.find(key);
                    if (last != lastBrowse.end() && now - last->second < std::chrono::seconds(1)) continue;
                    lastBrowse[key] = now;
                }
            }
            const sockaddr_in& target = unicast ? sender : multicast;
            for (const WebPrinterEntry& entry : entries) {
                if (stopRequested_) break;
                if (question.instance && MdnsInstanceName(entry, question.service) != question.name) continue;
                sendPacket(MakeMdnsResponse(entry, GetWebPort(), question.service,
                             &question, legacy, query.id), target);
            }
        }
    }
}

void PrinterServer::HandleHttpClient(SOCKET clientSocket, sockaddr_in clientAddress) {
    std::size_t headerEnd = 0;
    bool tooLarge = false;
    const std::string request = ReadHttpRequest(clientSocket, &headerEnd, &tooLarge);
    if (tooLarge) {
        SendHttpResponse(clientSocket, 413, "Payload Too Large", "text/plain; charset=utf-8", "Print job is too large");
        return;
    }
    if (request.empty()) {
        return;
    }

    std::istringstream stream(request);
    std::string method;
    std::string path;
    std::string version;
    stream >> method >> path >> version;

    if (method == "POST" && path.rfind("/ipp/", 0) == 0) {
        if (!GetConfigCopy().mobilePrintEnabled) {
            SendHttpResponse(clientSocket, 404, "Not Found", "text/plain", "Mobile printing is disabled");
            return;
        }
        HandleIppRequest(clientSocket, path, request, headerEnd, ClientIpLabel(clientAddress));
        return;
    }

    if (method != "GET") {
        SendHttpResponse(clientSocket, 405, "Method Not Allowed", "text/plain; charset=utf-8", "Only GET is supported");
        return;
    }

    const std::vector<WebPrinterEntry> entries = BuildWebEntries();

    if (path == "/" || path == "/index.html") {
        const std::string body = RenderWebPage();
        SendHttpResponse(clientSocket, 200, "OK", "text/html; charset=utf-8", body);
        return;
    }

    if (path.rfind("/download/", 0) == 0 && path.size() > 14) {
        const std::string token = path.substr(10);
        const std::size_t dot = token.find('.');
        const int index = std::atoi((dot == std::string::npos ? token : token.substr(0, dot)).c_str());
        for (const WebPrinterEntry& entry : entries) {
            if (entry.index == index) {
                const std::wstring batchName = SanitizeFileName(entry.printerName) + L"_" + std::to_wstring(entry.port) + L".bat";
                const std::string body = WideToUtf8(BuildInstallerBatchContent(entry));
                std::vector<std::pair<std::string, std::string>> headers;
                headers.push_back({"Content-Disposition", "attachment; filename=\"" + MakeAsciiDownloadName(batchName) +
                                                      "\"; filename*=UTF-8''" + UrlEncode(WideToUtf8(batchName))});
                SendHttpResponse(clientSocket, 200, "OK", "application/octet-stream", body, headers);
                return;
            }
        }
    }

    if (path.rfind("/driver/", 0) == 0 && path.size() > 11) {
        const std::string token = path.substr(8);
        const std::size_t dot = token.find('.');
        const int index = std::atoi((dot == std::string::npos ? token : token.substr(0, dot)).c_str());
        for (const WebPrinterEntry& entry : entries) {
            if (entry.index == index) {
                std::wstring archivePath;
                std::wstring errorText;
                if (EnsureDriverArchive(entry, &archivePath, &errorText) && FileExists(archivePath)) {
                    SendHttpFile(clientSocket, archivePath, "application/zip", WideToUtf8(entry.driverArchiveName));
                } else {
                    SendHttpResponse(clientSocket, 404, "Not Found", "text/plain; charset=utf-8", WideToUtf8(errorText.empty() ? L"Driver package unavailable." : errorText));
                }
                return;
            }
        }
    }

    SendHttpResponse(clientSocket, 404, "Not Found", "text/plain; charset=utf-8", "Not found");
}

void PrinterServer::HandleIppRequest(SOCKET clientSocket,
                                     const std::string& path,
                                     const std::string& request,
                                     std::size_t headerEnd,
                                     const std::wstring& clientIp) {
    // Job status requests may target the job URI advertised in the Print-Job response.
    const std::string pathToken = path.substr(5);
    const std::size_t pathSlash = pathToken.find('/');
    const std::string token = pathToken.substr(0, pathSlash);
    if (token.empty() || token.find_first_not_of("0123456789") != std::string::npos) {
        SendHttpResponse(clientSocket, 404, "Not Found", "text/plain; charset=utf-8", "Unknown printer");
        return;
    }
    const int printerIndex = std::atoi(token.c_str());
    const std::vector<WebPrinterEntry> entries = BuildWebEntries();
    const WebPrinterEntry* selected = nullptr;
    for (const WebPrinterEntry& entry : entries) {
        if (entry.index == printerIndex) {
            selected = &entry;
            break;
        }
    }
    if (selected == nullptr || request.size() < headerEnd + 8) {
        SendHttpResponse(clientSocket, 404, "Not Found", "text/plain; charset=utf-8", "Unknown printer");
        return;
    }

    const std::string body = request.substr(headerEnd);
    const unsigned char major = static_cast<unsigned char>(body[0]);
    const unsigned char minor = static_cast<unsigned char>(body[1]);
    const unsigned short operation = (static_cast<unsigned char>(body[2]) << 8) |
                                     static_cast<unsigned char>(body[3]);
    const unsigned long requestId = (static_cast<unsigned char>(body[4]) << 24) |
                                    (static_cast<unsigned char>(body[5]) << 16) |
                                    (static_cast<unsigned char>(body[6]) << 8) |
                                    static_cast<unsigned char>(body[7]);

    unsigned short status = 0x0000;
    std::wstring printError;
    unsigned long printedJobId = 0;
    std::vector<std::pair<unsigned long, MobileJob>> queriedJobs;
    const auto findRequestedJobId = [&]() -> unsigned long {
        const std::string rawId = ReadIppStringAttribute(body, "job-id", nullptr);
        if (rawId.size() == 4) {
            return (static_cast<unsigned long>(static_cast<unsigned char>(rawId[0])) << 24) |
                   (static_cast<unsigned long>(static_cast<unsigned char>(rawId[1])) << 16) |
                   (static_cast<unsigned long>(static_cast<unsigned char>(rawId[2])) << 8) |
                   static_cast<unsigned long>(static_cast<unsigned char>(rawId[3]));
        }
        // Alternatively identify the number from a job URI.
        const std::string uri = ReadIppStringAttribute(body, "job-uri", nullptr);
        const std::size_t slash = uri.rfind('/');
        const std::string suffix = slash == std::string::npos ? "" : uri.substr(slash + 1);
        if (!suffix.empty() && suffix.find_first_not_of("0123456789") == std::string::npos) {
            return static_cast<unsigned long>(std::strtoul(suffix.c_str(), nullptr, 10));
        }
        return 0;
    };
    const std::string requestedFormat = ReadIppStringAttribute(body, "document-format", nullptr);
    const auto formatSupported = [](const std::string& format) {
        return format.empty() || format == "application/pdf" || format == "image/jpeg" ||
               format == "image/png" || format == "image/urf";
    };
    Log(FormatString(UiText(L"IPP request 0x%04X received for %s.",
                            L"收到 IPP 要求 0x%04X，目標：%s。").c_str(),
                     operation, selected->printerName.c_str()));
    if (operation == 0x0002) {
        std::size_t documentOffset = 0;
        ReadIppStringAttribute(body, "__document_end__", &documentOffset);
        if (documentOffset == 0 || documentOffset > body.size() ||
            requestedFormat.empty() || !formatSupported(requestedFormat)) {
            status = 0x040A;
        } else {
            const std::vector<unsigned char> document(body.begin() + documentOffset, body.end());
            std::lock_guard<std::mutex> renderLock(mobilePrintMutex_);
            if (document.empty() || !PrintMobileDocument(document, requestedFormat, selected->printerName, clientIp, &printError)) {
                status = 0x0500;
            } else {
                printedJobId = nextMobileJobId_.fetch_add(1);
                std::lock_guard<std::mutex> lock(mobileJobsMutex_);
                MobileJob job;
                job.printerIndex = selected->index;
                job.printerName = selected->printerName;
                job.name = ReadIppStringAttribute(body, "job-name", nullptr);
                if (job.name.empty()) job.name = "PrtEasyServer Mobile Job";
                mobileJobs_[printedJobId] = job;
                while (mobileJobs_.size() > 96) mobileJobs_.erase(mobileJobs_.begin());
            }
        }
    } else if (operation == 0x0004) {
        if (!formatSupported(requestedFormat)) status = 0x040A;
    } else if (operation == 0x0009) {  // Get-Job-Attributes
        const unsigned long requestedJobId = findRequestedJobId();
        std::lock_guard<std::mutex> lock(mobileJobsMutex_);
        const auto it = mobileJobs_.find(requestedJobId);
        if (it == mobileJobs_.end() || it->second.printerIndex != selected->index) {
            status = 0x0406;  // client-error-not-found
        } else {
            queriedJobs.push_back(*it);
        }
    } else if (operation == 0x000A) {  // Get-Jobs
        const std::string whichJobs = ReadIppStringAttribute(body, "which-jobs", nullptr);
        // All our recorded jobs are completed *at the application/spool-submission layer*.
        if (whichJobs == "completed" || whichJobs == "all") {
            std::lock_guard<std::mutex> lock(mobileJobsMutex_);
            for (const auto& job : mobileJobs_) {
                if (job.second.printerIndex == selected->index) queriedJobs.push_back(job);
            }
        }
    } else if (operation != 0x000B) {
        // In particular do not claim Cancel-Job succeeded without calling Windows SetJob.
        status = 0x0501;  // server-error-operation-not-supported
    }

    std::string response;
    response.push_back(static_cast<char>(major == 0 ? 1 : major));
    response.push_back(static_cast<char>(minor));
    AppendIppU16(response, status);
    AppendIppU32(response, requestId);
    response.push_back(0x01);
    AppendIppAttribute(response, 0x47, "attributes-charset", "utf-8");
    AppendIppAttribute(response, 0x48, "attributes-natural-language", "en");

    if (status == 0x0000 && operation == 0x000B) {
        const std::string printerUri = "ipp://" + WideToUtf8(selected->hostIp) + ":" +
                                       std::to_string(GetWebPort()) + "/ipp/" + std::to_string(selected->index);
        const std::string printerUuid = "urn:uuid:" + MakePrinterUuid(*selected);
        const std::string adminUrl = "http://" + WideToUtf8(selected->hostIp) + ":" +
                                     std::to_string(GetWebPort()) + "/";
        response.push_back(0x04);
        AppendIppAttribute(response, 0x45, "printer-uri-supported", printerUri);
        AppendIppAttribute(response, 0x44, "uri-authentication-supported", "none");
        AppendIppAttribute(response, 0x44, "uri-security-supported", "none");
        AppendIppAttribute(response, 0x42, "printer-name", WideToUtf8(selected->printerName));
        AppendIppAttribute(response, 0x41, "printer-info", WideToUtf8(selected->printerName));
        AppendIppAttribute(response, 0x42, "printer-make-and-model", WideToUtf8(selected->driverName));
        AppendIppAttribute(response, 0x41, "printer-location", "PrtEasyServer");
        AppendIppAttribute(response, 0x45, "printer-more-info", adminUrl);
        AppendIppAttribute(response, 0x45, "printer-uuid", printerUuid);
        AppendIppAttribute(response, 0x42, "printer-dns-sd-name", WideToUtf8(selected->printerName));
        AppendIppIntegerAttribute(response, 0x23, "printer-state", 3);
        AppendIppAttribute(response, 0x44, "printer-state-reasons", "none");
        AppendIppBooleanAttribute(response, "printer-is-accepting-jobs", true);
        AppendIppIntegerAttribute(response, 0x21, "queued-job-count", 0);
        AppendIppAttribute(response, 0x44, "ipp-versions-supported", "1.1");
        AppendIppAttribute(response, 0x44, "", "2.0");
        AppendIppIntegerAttribute(response, 0x23, "operations-supported", 0x0002);
        AppendIppIntegerAttribute(response, 0x23, "", 0x0004);
        AppendIppIntegerAttribute(response, 0x23, "", 0x0009);
        AppendIppIntegerAttribute(response, 0x23, "", 0x000A);
        AppendIppIntegerAttribute(response, 0x23, "", 0x000B);
        AppendIppAttribute(response, 0x47, "charset-configured", "utf-8");
        AppendIppAttribute(response, 0x47, "charset-supported", "utf-8");
        AppendIppAttribute(response, 0x48, "natural-language-configured", "en");
        AppendIppAttribute(response, 0x48, "generated-natural-language-supported", "en");
        // iPad 若優先選 PDF 會依賴外部閱讀器的 printto；URF 可由本程式直接解碼列印。
        AppendIppAttribute(response, 0x49, "document-format-default", "image/urf");
        AppendIppAttribute(response, 0x49, "document-format-preferred", "image/urf");
        AppendIppAttribute(response, 0x49, "document-format-supported", "image/urf");
        AppendIppAttribute(response, 0x49, "", "image/jpeg");
        AppendIppAttribute(response, 0x49, "", "image/png");
        AppendIppAttribute(response, 0x44, "urf-supported", "W8");
        AppendIppAttribute(response, 0x44, "", "SRGB24");
        AppendIppAttribute(response, 0x44, "", "CP1");
        AppendIppAttribute(response, 0x44, "", "RS300");
        AppendIppAttribute(response, 0x44, "compression-supported", "none");
        AppendIppAttribute(response, 0x44, "pdl-override-supported", "attempted");
        AppendIppBooleanAttribute(response, "color-supported", true);
        AppendIppAttribute(response, 0x44, "print-color-mode-default", "color");
        AppendIppAttribute(response, 0x44, "print-color-mode-supported", "monochrome");
        AppendIppAttribute(response, 0x44, "", "color");
        AppendIppAttribute(response, 0x44, "sides-default", "one-sided");
        AppendIppAttribute(response, 0x44, "sides-supported", "one-sided");
        AppendIppAttribute(response, 0x44, "media-default", "iso_a4_210x297mm");
        AppendIppAttribute(response, 0x44, "media-ready", "iso_a4_210x297mm");
        AppendIppAttribute(response, 0x44, "media-supported", "iso_a4_210x297mm");
        AppendIppAttribute(response, 0x44, "", "na_letter_8.5x11in");
        AppendIppIntegerAttribute(response, 0x21, "copies-default", 1);
        AppendIppRangeAttribute(response, "copies-supported", 1, 1);
        AppendIppIntegerAttribute(response, 0x23, "orientation-requested-default", 3);
        AppendIppIntegerAttribute(response, 0x23, "orientation-requested-supported", 3);
        AppendIppIntegerAttribute(response, 0x23, "", 4);
        AppendIppIntegerAttribute(response, 0x23, "", 5);
        AppendIppIntegerAttribute(response, 0x23, "", 6);
        AppendIppIntegerAttribute(response, 0x23, "print-quality-default", 4);
        AppendIppIntegerAttribute(response, 0x23, "print-quality-supported", 4);
        AppendIppResolutionAttribute(response, "printer-resolution-default", 300);
        AppendIppResolutionAttribute(response, "printer-resolution-supported", 300);
        AppendIppIntegerAttribute(response, 0x23, "finishings-default", 3);
        AppendIppIntegerAttribute(response, 0x23, "finishings-supported", 3);
        AppendIppAttribute(response, 0x44, "media-source-supported", "auto");
        AppendIppAttribute(response, 0x44, "media-type-supported", "stationery");
        AppendIppAttribute(response, 0x44, "output-bin-supported", "face-down");
        AppendIppAttribute(response, 0x44, "printer-kind", "document");
        AppendIppAttribute(response, 0x44, "ipp-features-supported", "airprint-1.8");
        AppendIppBooleanAttribute(response, "multiple-document-jobs-supported", false);
    } else if (status == 0x0000 && (operation == 0x0002 || operation == 0x0009 || operation == 0x000A)) {
        const auto emitJob = [&](unsigned long id, const MobileJob& job) {
            response.push_back(0x02);
            AppendIppIntegerAttribute(response, 0x21, "job-id", id);
            AppendIppAttribute(response, 0x45, "job-uri", "ipp://" + WideToUtf8(selected->hostIp) + ":" +
                               std::to_string(GetWebPort()) + "/ipp/" + std::to_string(selected->index) + "/jobs/" + std::to_string(id));
            AppendIppAttribute(response, 0x42, "job-name", job.name);
            AppendIppIntegerAttribute(response, 0x23, "job-state", static_cast<unsigned long>(job.state));
            AppendIppAttribute(response, 0x44, "job-state-reasons", "job-completed-successfully");
        };
        if (operation == 0x0002) {
            MobileJob job;
            job.name = ReadIppStringAttribute(body, "job-name", nullptr);
            if (job.name.empty()) job.name = "PrtEasyServer Mobile Job";
            emitJob(printedJobId, job);
        } else {
            for (const auto& job : queriedJobs) emitJob(job.first, job.second);
        }
    } else if (!printError.empty()) {
        AppendIppAttribute(response, 0x41, "status-message", WideToUtf8(printError));
    }
    response.push_back(0x03);
    SendHttpResponse(clientSocket, 200, "OK", "application/ipp", response);

    if (status == 0x0000 && operation == 0x0002) {
        Log(FormatString(UiText(L"Mobile print job sent to printer: %s (source IP: %s)",
                                L"手機列印工作已送到印表機：%s（來源 IP：%s）").c_str(),
                         selected->printerName.c_str(), clientIp.c_str()));
    } else if (!printError.empty()) {
        Log(FormatString(UiText(L"Mobile print job failed for %s (source IP: %s): %s",
                                L"手機列印工作失敗 %s（來源 IP：%s）：%s").c_str(),
                         selected->printerName.c_str(), clientIp.c_str(), printError.c_str()));
    }
}

bool PrinterServer::QueryDriverManifest(const WebPrinterEntry& entry, DriverManifestInfo* info, std::wstring* errorText) const {
    if (info == nullptr) {
        return false;
    }

    HANDLE printerHandle = nullptr;
    if (!::OpenPrinterW(const_cast<LPWSTR>(entry.printerName.c_str()), &printerHandle, nullptr)) {
        if (errorText) {
            *errorText = L"OpenPrinter failed while reading driver details.";
        }
        return false;
    }

    DWORD needed = 0;
    ::GetPrinterDriverW(printerHandle, nullptr, 6, nullptr, 0, &needed);
    if (needed == 0) {
        ::ClosePrinter(printerHandle);
        if (errorText) {
            *errorText = L"GetPrinterDriver could not report the required buffer size.";
        }
        return false;
    }

    std::vector<unsigned char> buffer(needed);
    if (!::GetPrinterDriverW(printerHandle, nullptr, 6, buffer.data(), needed, &needed)) {
        ::ClosePrinter(printerHandle);
        if (errorText) {
            *errorText = L"GetPrinterDriver failed.";
        }
        return false;
    }

    DRIVER_INFO_6W* driver = reinterpret_cast<DRIVER_INFO_6W*>(buffer.data());
    DriverManifestInfo manifest;
    manifest.driverName = driver->pName ? driver->pName : entry.driverName;
    manifest.archiveName = entry.driverArchiveName;
    manifest.infPath = GetDriverInfPathFromRegistry(manifest.driverName, driver->pEnvironment ? driver->pEnvironment : L"Windows x64");

    if (manifest.infPath.empty()) {
        ::ClosePrinter(printerHandle);
        if (errorText) {
            *errorText = L"INF path for the printer driver was not found in the registry.";
        }
        return false;
    }

    manifest.sourceFolder = manifest.infPath.substr(0, manifest.infPath.find_last_of(L"\\/"));

    std::vector<std::wstring> files;
    auto addFile = [&files](const std::wstring& path) {
        const std::wstring trimmed = Trim(path);
        if (trimmed.empty() || !FileExists(trimmed)) {
            return;
        }
        if (std::find(files.begin(), files.end(), trimmed) == files.end()) {
            files.push_back(trimmed);
        }
    };

    addFile(manifest.infPath);
    addFile(driver->pDriverPath ? driver->pDriverPath : L"");
    addFile(driver->pDataFile ? driver->pDataFile : L"");
    addFile(driver->pConfigFile ? driver->pConfigFile : L"");
    addFile(driver->pHelpFile ? driver->pHelpFile : L"");
    for (const std::wstring& dependent : SplitMultiSz(driver->pDependentFiles)) {
        addFile(dependent);
    }

    ::ClosePrinter(printerHandle);

    if (files.empty()) {
        if (errorText) {
            *errorText = L"No driver files were collected for packaging.";
        }
        return false;
    }

    manifest.files = files;

    if (!IsDriverStoreDirectory(manifest.sourceFolder)) {
        const std::vector<std::wstring> fileHints = BuildFileHintsFromPaths(manifest.files);
        std::wstring driverStoreFolder;
        std::wstring driverStoreInfPath;
        if (FindBestDriverStorePackage(manifest.driverName, fileHints, &driverStoreFolder, &driverStoreInfPath)) {
            manifest.sourceFolder = driverStoreFolder;
            manifest.infPath = driverStoreInfPath;
        }
    }

    *info = manifest;
    return true;
}

std::wstring PrinterServer::GetDriverArchivePath(const std::wstring& driverName) const {
    return JoinPath(GetModuleDirectory(), SanitizeFileName(driverName) + L".zip");
}

bool PrinterServer::CreateDriverArchiveFromManifest(const DriverManifestInfo& info, const std::wstring& archivePath, std::wstring* errorText) const {
    const std::wstring tempRoot = JoinPath(GetEnvVar(L"TEMP").empty() ? L"C:\\Windows\\Temp" : GetEnvVar(L"TEMP"),
                                           L"PrtEasyServer_" + SanitizeToken(info.driverName) + L"_" + std::to_wstring(::GetTickCount()));
    const std::wstring tempFiles = JoinPath(tempRoot, L"files");
    EnsureDirectory(tempFiles);

    int duplicateIndex = 1;
    for (const std::wstring& sourcePath : info.files) {
        std::wstring fileName = sourcePath.substr(sourcePath.find_last_of(L"\\/") + 1);
        std::wstring destPath = JoinPath(tempFiles, fileName);
        while (FileExists(destPath)) {
            const std::size_t dot = fileName.find_last_of(L'.');
            if (dot == std::wstring::npos) {
                destPath = JoinPath(tempFiles, fileName + L"_" + std::to_wstring(duplicateIndex++));
            } else {
                destPath = JoinPath(tempFiles,
                                    fileName.substr(0, dot) + L"_" + std::to_wstring(duplicateIndex++) + fileName.substr(dot));
            }
        }
        if (!CopyFileOverwrite(sourcePath, destPath)) {
            if (errorText) {
                *errorText = L"CopyFile failed while preparing the driver package.";
            }
            DeleteDirectoryTree(tempRoot);
            return false;
        }
    }

    DeleteFileW(archivePath.c_str());

    std::wstring zipScript =
        L"$zipPath = " + QuoteForPowerShell(archivePath) + L"\n"
        L"$sourcePath = " + QuoteForPowerShell(tempFiles) + L"\n"
        L"if (Test-Path -LiteralPath $zipPath) { Remove-Item -LiteralPath $zipPath -Force }\n"
        L"[System.IO.File]::WriteAllBytes($zipPath, [byte[]](80,75,5,6,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0))\n"
        L"$shell = New-Object -ComObject Shell.Application\n"
        L"$zipNs = $shell.NameSpace($zipPath)\n"
        L"$srcNs = $shell.NameSpace($sourcePath)\n"
        L"if (($null -eq $zipNs) -or ($null -eq $srcNs)) { throw 'Shell.Application ZIP namespace unavailable.' }\n"
        L"$expected = (Get-ChildItem -LiteralPath $sourcePath -File | Measure-Object).Count\n"
        L"function Count-ZipFiles($folder) { $count = 0; foreach ($item in $folder.Items()) { if ($item.IsFolder) { $count += Count-ZipFiles $item.GetFolder } else { $count++ } }; return $count }\n"
        L"$zipNs.CopyHere($srcNs.Items(), 16)\n"
        L"for ($i = 0; $i -lt 80; $i++) {\n"
        L"    Start-Sleep -Milliseconds 500\n"
        L"    if ((Count-ZipFiles $zipNs) -ge $expected) { break }\n"
        L"}\n"
        L"if ((Count-ZipFiles $zipNs) -lt $expected) { throw 'ZIP creation timed out before all files were copied.' }\n";

    DWORD exitCode = 0;
    std::wstring output;
    const bool ran = RunPowerShellScript(zipScript, &exitCode, &output);

    DeleteDirectoryTree(tempRoot);

    if (!ran || exitCode != 0 || !FileExists(archivePath)) {
        if (errorText) {
            *errorText = output.empty() ? L"PowerShell ZIP creation failed." : output;
        }
        return false;
    }
    return true;
}

bool PrinterServer::CreateDriverArchiveFromFolder(const std::wstring& sourceFolder, const std::wstring& archivePath, std::wstring* errorText) const {
    if (!DirectoryExists(sourceFolder)) {
        if (errorText) {
            *errorText = L"Driver source folder does not exist.";
        }
        return false;
    }

    const std::vector<std::wstring> files = EnumerateFilesRecursive(sourceFolder);
    if (files.empty()) {
        if (errorText) {
            *errorText = L"No files were found in the driver source folder.";
        }
        return false;
    }

    const std::wstring tempRoot = JoinPath(GetEnvVar(L"TEMP").empty() ? L"C:\\Windows\\Temp" : GetEnvVar(L"TEMP"),
                                           L"PrtEasyServer_pkg_" + std::to_wstring(::GetTickCount()));
    const std::wstring tempFiles = JoinPath(tempRoot, L"files");
    EnsureDirectory(tempFiles);

    for (const std::wstring& sourcePath : files) {
        std::wstring relativePath = sourcePath.substr(sourceFolder.size());
        while (!relativePath.empty() && (relativePath.front() == L'\\' || relativePath.front() == L'/')) {
            relativePath.erase(relativePath.begin());
        }
        if (relativePath.empty()) {
            continue;
        }

        const std::wstring destPath = JoinPath(tempFiles, relativePath);
        if (!CopyFileOverwrite(sourcePath, destPath)) {
            if (errorText) {
                *errorText = L"CopyFile failed while copying the full driver package folder.";
            }
            DeleteDirectoryTree(tempRoot);
            return false;
        }
    }

    DeleteFileW(archivePath.c_str());
    std::wstring zipScript =
        L"$zipPath = " + QuoteForPowerShell(archivePath) + L"\n"
        L"$sourcePath = " + QuoteForPowerShell(tempFiles) + L"\n"
        L"if (Test-Path -LiteralPath $zipPath) { Remove-Item -LiteralPath $zipPath -Force }\n"
        L"[System.IO.File]::WriteAllBytes($zipPath, [byte[]](80,75,5,6,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0))\n"
        L"$shell = New-Object -ComObject Shell.Application\n"
        L"$zipNs = $shell.NameSpace($zipPath)\n"
        L"$srcNs = $shell.NameSpace($sourcePath)\n"
        L"if (($null -eq $zipNs) -or ($null -eq $srcNs)) { throw 'Shell.Application ZIP namespace unavailable.' }\n"
        L"$expected = (Get-ChildItem -LiteralPath $sourcePath -Recurse -File | Measure-Object).Count\n"
        L"function Count-ZipFiles($folder) { $count = 0; foreach ($item in $folder.Items()) { if ($item.IsFolder) { $count += Count-ZipFiles $item.GetFolder } else { $count++ } }; return $count }\n"
        L"$zipNs.CopyHere($srcNs.Items(), 16)\n"
        L"for ($i = 0; $i -lt 160; $i++) {\n"
        L"    Start-Sleep -Milliseconds 500\n"
        L"    if ((Count-ZipFiles $zipNs) -ge $expected) { break }\n"
        L"}\n"
        L"if ((Count-ZipFiles $zipNs) -lt $expected) { throw 'ZIP creation timed out before all files were copied.' }\n";

    DWORD exitCode = 0;
    std::wstring output;
    const bool ran = RunPowerShellScript(zipScript, &exitCode, &output);

    DeleteDirectoryTree(tempRoot);

    if (!ran || exitCode != 0 || !FileExists(archivePath)) {
        if (errorText) {
            *errorText = output.empty() ? L"PowerShell ZIP creation failed for the driver folder." : output;
        }
        return false;
    }
    return true;
}

bool PrinterServer::EnsureDriverArchive(const WebPrinterEntry& entry, std::wstring* archivePath, std::wstring* errorText) {
    std::lock_guard<std::mutex> lock(driverMutex_);
    const std::wstring finalPath = entry.driverArchivePath.empty() ? GetDriverArchivePath(entry.driverName) : entry.driverArchivePath;
    if (archivePath) {
        *archivePath = finalPath;
    }
    if (FileExists(finalPath)) {
        return true;
    }

    DriverManifestInfo info;
    std::wstring queryError;
    if (!QueryDriverManifest(entry, &info, &queryError)) {
        if (errorText) {
            *errorText = queryError;
        }
        return false;
    }

    std::wstring createError;
    const bool preferFullFolder = !info.sourceFolder.empty() &&
                                  DirectoryExists(info.sourceFolder) &&
                                  !IsWindowsInfDirectory(info.sourceFolder);

    bool ok = false;
    if (preferFullFolder) {
        ok = CreateDriverArchiveFromFolder(info.sourceFolder, finalPath, &createError);
        if (!ok && IsDriverStoreDirectory(info.sourceFolder)) {
            // DriverStore folder should have been enough; fall back only as last resort.
            std::wstring manifestError;
            if (CreateDriverArchiveFromManifest(info, finalPath, &manifestError)) {
                ok = true;
            } else if (createError.empty()) {
                createError = manifestError;
            }
        }
    } else {
        ok = CreateDriverArchiveFromManifest(info, finalPath, &createError);
    }

    if (!ok) {
        if (errorText) {
            *errorText = createError;
        }
        return false;
    }
    return true;
}

void PrinterServer::StartDriverPackagingThread() {
    if (driverThread_.joinable()) {
        driverThread_.join();
    }
    driverThread_ = std::thread(&PrinterServer::DriverPackagingWorker, this);
}

void PrinterServer::DriverPackagingWorker() {
    std::vector<WebPrinterEntry> entries = BuildWebEntries();
    std::vector<std::wstring> seen;
    for (const WebPrinterEntry& entry : entries) {
        if (stopRequested_) {
            return;
        }
        if (std::find(seen.begin(), seen.end(), entry.driverArchiveName) != seen.end()) {
            continue;
        }
        seen.push_back(entry.driverArchiveName);

        std::wstring archivePath;
        std::wstring errorText;
        if (EnsureDriverArchive(entry, &archivePath, &errorText)) {
            Log(FormatString(UiText(L"Driver package ready: %s",
                                    L"驅動封裝完成: %s").c_str(),
                             archivePath.c_str()));
        } else {
            Log(FormatString(UiText(L"Driver package skipped for %s: %s",
                                    L"略過驅動封裝 %s: %s").c_str(),
                             entry.driverName.c_str(), errorText.c_str()));
        }
    }
}

std::wstring PrinterServer::BuildInstallerBatchContent(const WebPrinterEntry& entry) const {
    const AppConfig config = GetConfigCopy();
    LocalizationManager localizer;
    localizer.Initialize(config.language);

    const auto escapePsLiteral = [](const std::wstring& value) {
        return ReplaceAll(value, L"'", L"''");
    };

    DriverManifestInfo manifest;
    std::wstring manifestError;
    std::wstring infName;
    if (QueryDriverManifest(entry, &manifest, &manifestError)) {
        infName = manifest.infPath.substr(manifest.infPath.find_last_of(L"\\/") + 1);
    }

    std::wstring psScriptTemplate;
    psScriptTemplate.reserve(24000);
    psScriptTemplate += LR"PS(
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
Add-Type -AssemblyName System.Windows.Forms
$printerName = '__PRINTER_NAME__'
$requestedDriverName = '__DRIVER_NAME__'
$driverName = '__DRIVER_NAME__'
$portName = '__PORT_NAME__'
$hostName = '__HOST_NAME__'
$hostIp = '__HOST_IP__'
$portNumber = __PORT_NUMBER__
$driverArchiveName = '__DRIVER_ARCHIVE_NAME__'
$driverInfName = '__DRIVER_INF_NAME__'
$successTitle = '__INSTALLER_SUCCESS_TITLE__'
$successMessage = '__INSTALLER_SUCCESS_MESSAGE__'
$missingTitle = '__INSTALLER_MISSING_TITLE__'
$missingMessage = '__INSTALLER_MISSING_MESSAGE__'
$queueFailedTitle = '__INSTALLER_QUEUE_FAILED_TITLE__'
$queueFailedMessage = '__INSTALLER_QUEUE_FAILED_MESSAGE__'
$extractArchiveError = '__INSTALLER_ERROR_EXTRACT_ARCHIVE__'
$createPortError = '__INSTALLER_ERROR_CREATE_PORT__'
$scriptDir = $env:SCRIPT_DIR
if (($null -eq $scriptDir) -or ([string]$scriptDir).Trim() -eq '') {
    $scriptDir = (Get-Location).Path
}
$driverArchivePath = Join-Path -Path $scriptDir -ChildPath $driverArchiveName
$driverTempRoot = Join-Path -Path $env:TEMP -ChildPath ('PrtEasyServer_' + [System.IO.Path]::GetFileNameWithoutExtension($driverArchiveName))
function Test-Command($name) {
    return [bool](Get-Command -Name $name -ErrorAction SilentlyContinue)
}
function Escape-WqlValue($value) {
    if ($null -eq $value) { return '' }
    return ([string]$value).Replace("'", "''")
}
function Get-PrintingAdminScript($scriptName) {
    $baseFolder = Join-Path -Path $env:WINDIR -ChildPath 'System32/Printing_Admin_Scripts'
    $candidates = @()
    foreach ($language in @($PSUICulture, $PSCulture, 'en-US')) {
        if (($null -ne $language) -and ([string]$language).Trim() -ne '') {
            $candidates += (Join-Path -Path $baseFolder -ChildPath ($language + '/' + $scriptName))
        }
    }
    $candidates += (Join-Path -Path $baseFolder -ChildPath $scriptName)
    foreach ($candidate in $candidates) {
        if (Test-Path -LiteralPath $candidate) {
            return $candidate
        }
    }
    return $null
}
$targetHost = $hostName
try { [System.Net.Dns]::GetHostAddresses($hostName) | Out-Null } catch { $targetHost = $hostIp }
function Get-InstalledPrinterPort($targetPortName) {
    if (Test-Command 'Get-PrinterPort') {
        return Get-PrinterPort -Name $targetPortName -ErrorAction SilentlyContinue
    }
    $escaped = Escape-WqlValue $targetPortName
    return Get-WmiObject -Class Win32_TCPIPPrinterPort -Filter ('Name=''' + $escaped + '''') -ErrorAction SilentlyContinue
}
function Ensure-PrinterPort($targetPortName, $targetHostName, $targetPortNumber) {
    if (Get-InstalledPrinterPort $targetPortName) {
        return $true
    }
    if (Test-Command 'Add-PrinterPort') {
        Add-PrinterPort -Name $targetPortName -PrinterHostAddress $targetHostName -PortNumber $targetPortNumber
        return [bool](Get-InstalledPrinterPort $targetPortName)
    }
    $prnport = Get-PrintingAdminScript 'prnport.vbs'
    if (-not $prnport) {
        return $false
    }
    $portArgs = @('//nologo', $prnport, '-a', '-r', $targetPortName, '-h', $targetHostName, '-o', 'raw', '-n', [string]$targetPortNumber)
    $portProcess = Start-Process -FilePath 'cscript.exe' -ArgumentList $portArgs -PassThru -Wait -WindowStyle Hidden
    if ($portProcess.ExitCode -eq 0) { Start-Sleep -Milliseconds 500 }
    return [bool](Get-InstalledPrinterPort $targetPortName)
}
function Get-InstalledDriver($targetName) {
    if (($null -eq $targetName) -or ([string]$targetName).Trim() -eq '') { return $null }
    if (Test-Command 'Get-PrinterDriver') {
        $matched = Get-PrinterDriver -Name $targetName -ErrorAction SilentlyContinue
        if (-not $matched) {
            $matched = Get-PrinterDriver -ErrorAction SilentlyContinue |
                Where-Object { $_.Name -eq $targetName -or $_.Name -like ($targetName + '*') -or $targetName -like ($_.Name + '*') } |
                Select-Object -First 1
        }
        if ($matched) { return $matched }
    }
    $drivers = Get-WmiObject -Class Win32_PrinterDriver -ErrorAction SilentlyContinue
    if (-not $drivers) { return $null }
    return $drivers |
        Where-Object { $_.Name -eq $targetName -or $_.Name -like ($targetName + '*') -or $targetName -like ($_.Name + '*') } |
        Select-Object -First 1
}
)PS";
    psScriptTemplate += LR"PS(
function Get-InstalledPrinter($targetPrinterName) {
    if (Test-Command 'Get-Printer') {
        return Get-Printer -Name $targetPrinterName -ErrorAction SilentlyContinue
    }
    $escaped = Escape-WqlValue $targetPrinterName
    return Get-WmiObject -Class Win32_Printer -Filter ('Name=''' + $escaped + '''') -ErrorAction SilentlyContinue
}
function Expand-ZipCompat($zipPath, $destinationPath) {
    if (Test-Path -LiteralPath $destinationPath) {
        Remove-Item -LiteralPath $destinationPath -Recurse -Force
    }
    New-Item -ItemType Directory -Path $destinationPath -Force | Out-Null
    if (Test-Command 'Expand-Archive') {
        Expand-Archive -LiteralPath $zipPath -DestinationPath $destinationPath -Force
        return
    }
    try {
        Add-Type -AssemblyName System.IO.Compression.FileSystem -ErrorAction Stop
        [System.IO.Compression.ZipFile]::ExtractToDirectory($zipPath, $destinationPath)
        return
    } catch {
    }
    $shell = New-Object -ComObject Shell.Application
    $archiveNamespace = $shell.NameSpace($zipPath)
    $destinationNamespace = $shell.NameSpace($destinationPath)
    if ($archiveNamespace -and $destinationNamespace) {
        $destinationNamespace.CopyHere($archiveNamespace.Items(), 16)
        Start-Sleep -Seconds 2
        return
    }
    throw $extractArchiveError
}
function Install-DriverFromInf($infPath, $modelName) {
    $printUiArgs = @(
        'printui.dll,PrintUIEntry',
        '/ia',
        ('/m "{0}"' -f $modelName),
        ('/f "{0}"' -f $infPath),
        '/q'
    )
    $installProcess = Start-Process -FilePath 'rundll32.exe' -ArgumentList $printUiArgs -PassThru -Wait -WindowStyle Hidden
    if ($installProcess.ExitCode -eq 0) { Start-Sleep -Milliseconds 800 }
    return Get-InstalledDriver $modelName
}
function Install-PrinterFromInf($infPath, $modelName, $targetPrinterName, $targetPortName) {
    $printUiArgs = @(
        'printui.dll,PrintUIEntry',
        '/if',
        ('/b "{0}"' -f $targetPrinterName),
        ('/f "{0}"' -f $infPath),
        ('/r "{0}"' -f $targetPortName),
        ('/m "{0}"' -f $modelName),
        '/z',
        '/q'
    )
    $installProcess = Start-Process -FilePath 'rundll32.exe' -ArgumentList $printUiArgs -PassThru -Wait -WindowStyle Hidden
    if ($installProcess.ExitCode -eq 0) { Start-Sleep -Milliseconds 1200 }
    return Get-InstalledPrinter $targetPrinterName
}
function Install-DriverPackage($rootPath, $expectedInfName, $modelName) {
    $candidateInfs = @()
    if (($null -ne $expectedInfName) -and ([string]$expectedInfName).Trim() -ne '') {
        foreach ($item in (Get-ChildItem -LiteralPath $rootPath -Filter $expectedInfName -Recurse -ErrorAction SilentlyContinue | Where-Object { -not $_.PSIsContainer })) {
            if ($candidateInfs -notcontains $item.FullName) { $candidateInfs += $item.FullName }
        }
    }
    foreach ($item in (Get-ChildItem -LiteralPath $rootPath -Filter '*.inf' -Recurse -ErrorAction SilentlyContinue | Where-Object { -not $_.PSIsContainer })) {
        if ($candidateInfs -notcontains $item.FullName) { $candidateInfs += $item.FullName }
    }
    foreach ($infPath in $candidateInfs) {
        try {
            $resolved = Install-DriverFromInf $infPath $modelName
            if ($resolved) { return (New-Object PSObject -Property @{ Name = $resolved.Name; InfPath = $infPath }) }
        } catch {
        }
    }
    return $null
}
)PS";
    psScriptTemplate += LR"PS(
function Install-PrinterPackage($rootPath, $expectedInfName, $modelNames, $targetPrinterName, $targetPortName) {
    $candidateInfs = @()
    if (($null -ne $expectedInfName) -and ([string]$expectedInfName).Trim() -ne '') {
        foreach ($item in (Get-ChildItem -LiteralPath $rootPath -Filter $expectedInfName -Recurse -ErrorAction SilentlyContinue | Where-Object { -not $_.PSIsContainer })) {
            if ($candidateInfs -notcontains $item.FullName) { $candidateInfs += $item.FullName }
        }
    }
    foreach ($item in (Get-ChildItem -LiteralPath $rootPath -Filter '*.inf' -Recurse -ErrorAction SilentlyContinue | Where-Object { -not $_.PSIsContainer })) {
        if ($candidateInfs -notcontains $item.FullName) { $candidateInfs += $item.FullName }
    }
    foreach ($infPath in $candidateInfs) {
        foreach ($modelName in $modelNames) {
            if (($null -eq $modelName) -or ([string]$modelName).Trim() -eq '') { continue }
            try {
                $installedPrinter = Install-PrinterFromInf $infPath $modelName $targetPrinterName $targetPortName
                if ($installedPrinter) { return $installedPrinter }
            } catch {
            }
        }
    }
    return $null
}
function Ensure-PrinterQueue($targetPrinterName, $targetDriverName, $targetPortName) {
    if (Get-InstalledPrinter $targetPrinterName) { return $true }
    if (Test-Command 'Add-Printer') {
        Add-Printer -Name $targetPrinterName -DriverName $targetDriverName -PortName $targetPortName
        return [bool](Get-InstalledPrinter $targetPrinterName)
    }
    $prnmngr = Get-PrintingAdminScript 'prnmngr.vbs'
    if (-not $prnmngr) { return $false }
    $printerArgs = @('//nologo', $prnmngr, '-a', '-p', $targetPrinterName, '-m', $targetDriverName, '-r', $targetPortName)
    $printerProcess = Start-Process -FilePath 'cscript.exe' -ArgumentList $printerArgs -PassThru -Wait -WindowStyle Hidden
    if ($printerProcess.ExitCode -eq 0) { Start-Sleep -Milliseconds 800 }
    return [bool](Get-InstalledPrinter $targetPrinterName)
}
function Optimize-PrinterQueueForRawPort($targetPrinterName) {
    if (($null -eq $targetPrinterName) -or ([string]$targetPrinterName).Trim() -eq '') { return }
    $currentProcessor = ''
    try {
        if (Test-Command 'Get-Printer') {
            $printerInfo = Get-Printer -Name $targetPrinterName -ErrorAction SilentlyContinue
            if ($printerInfo) {
                $currentProcessor = [string]$printerInfo.PrintProcessor
            }
        }
    } catch {
    }
    try {
        if (Test-Command 'Set-Printer') {
            if ($currentProcessor.Trim().ToLowerInvariant() -eq 'winprint') {
                Set-Printer -Name $targetPrinterName -Datatype 'RAW' -ErrorAction Stop | Out-Null
                return
            }
        }
    } catch {
    }
    try {
        $escaped = Escape-WqlValue $targetPrinterName
        $wmiPrinter = Get-WmiObject -Class Win32_Printer -Filter ('Name=''' + $escaped + '''') -ErrorAction SilentlyContinue
        if ($wmiPrinter) {
            $wmiProcessor = [string]$wmiPrinter.PrintProcessor
            if ($wmiProcessor.Trim().ToLower() -eq 'winprint') {
                $wmiPrinter.PrintJobDataType = 'RAW'
                $null = $wmiPrinter.Put()
            }
        }
    } catch {
    }
}
if (-not (Ensure-PrinterPort $portName $targetHost $portNumber)) {
    throw ($createPortError + $portName)
}
$packageExpanded = $false
$driverExists = Get-InstalledDriver $driverName
if ($driverExists) { $driverName = $driverExists.Name }
if ((-not $driverExists) -and (Test-Path -LiteralPath $driverArchivePath)) {
    try {
        Expand-ZipCompat $driverArchivePath $driverTempRoot
        $packageExpanded = $true
        $installedDriver = Install-DriverPackage $driverTempRoot $driverInfName $requestedDriverName
        if ($installedDriver) {
            $driverExists = Get-InstalledDriver $installedDriver.Name
            if ($driverExists) { $driverName = $driverExists.Name }
        }
    } catch {
    }
}
$queueCreated = $false
if ($driverExists) {
    $queueCreated = Ensure-PrinterQueue $printerName $driverName $portName
    if ($queueCreated) {
        Optimize-PrinterQueueForRawPort $printerName
    }
}
)PS";
    psScriptTemplate += LR"PS(
if ((-not $queueCreated) -and (Test-Path -LiteralPath $driverArchivePath)) {
    if (-not $packageExpanded) {
        try {
            Expand-ZipCompat $driverArchivePath $driverTempRoot
            $packageExpanded = $true
        } catch {
        }
    }
}
if ((-not $queueCreated) -and $packageExpanded) {
    $modelNames = @()
    foreach ($candidateName in @($driverName, $requestedDriverName)) {
        if (($null -ne $candidateName) -and ([string]$candidateName).Trim() -ne '' -and ($modelNames -notcontains $candidateName)) {
            $modelNames += $candidateName
        }
    }
    try {
        $installedPrinter = Install-PrinterPackage $driverTempRoot $driverInfName $modelNames $printerName $portName
        if ($installedPrinter) {
            $queueCreated = $true
            Optimize-PrinterQueueForRawPort $printerName
        }
    } catch {
    }
}
if (Test-Path -LiteralPath $driverTempRoot) {
    try { Remove-Item -LiteralPath $driverTempRoot -Recurse -Force } catch {}
}
$openPrintersFolder = {
    try {
        $shell = New-Object -ComObject Shell.Application
        $shell.Open('shell:PrintersFolder')
    } catch {
        Start-Process explorer.exe -ArgumentList 'shell:PrintersFolder'
    }
}
$printerInstalled = Get-InstalledPrinter $printerName
if ((-not $printerInstalled) -and $queueCreated) {
    $printerInstalled = Get-InstalledPrinter $printerName
}
if ($printerInstalled) {
    [System.Windows.Forms.MessageBox]::Show(
        $successMessage,
        $successTitle,
        [System.Windows.Forms.MessageBoxButtons]::OK,
        [System.Windows.Forms.MessageBoxIcon]::Information
    ) | Out-Null
    & $openPrintersFolder
} else {
    $manualTitle = $missingTitle
    $manualMessage = $missingMessage
    if ($driverExists) {
        $manualTitle = $queueFailedTitle
        $manualMessage = $queueFailedMessage
    }
    [System.Windows.Forms.MessageBox]::Show(
        $manualMessage,
        $manualTitle,
        [System.Windows.Forms.MessageBoxButtons]::OK,
        [System.Windows.Forms.MessageBoxIcon]::Warning
    ) | Out-Null
    Start-Process rundll32.exe -ArgumentList 'printui.dll,PrintUIEntry /il'
}
)PS";

    std::wstring psScript = psScriptTemplate;
    psScript = ReplaceAll(psScript, L"__INSTALLER_SUCCESS_TITLE__", escapePsLiteral(localizer.Get(L"installer_success_title")));
    psScript = ReplaceAll(psScript, L"__INSTALLER_SUCCESS_MESSAGE__", escapePsLiteral(localizer.Get(L"installer_success_message")));
    psScript = ReplaceAll(psScript, L"__INSTALLER_MISSING_TITLE__", escapePsLiteral(localizer.Get(L"installer_missing_title")));
    psScript = ReplaceAll(psScript, L"__INSTALLER_MISSING_MESSAGE__", escapePsLiteral(localizer.Get(L"installer_missing_message")));
    psScript = ReplaceAll(psScript, L"__INSTALLER_QUEUE_FAILED_TITLE__", escapePsLiteral(localizer.Get(L"installer_queue_failed_title")));
    psScript = ReplaceAll(psScript, L"__INSTALLER_QUEUE_FAILED_MESSAGE__", escapePsLiteral(localizer.Get(L"installer_queue_failed_message")));
    psScript = ReplaceAll(psScript, L"__INSTALLER_ERROR_EXTRACT_ARCHIVE__", escapePsLiteral(localizer.Get(L"installer_error_extract_archive")));
    psScript = ReplaceAll(psScript, L"__INSTALLER_ERROR_CREATE_PORT__", escapePsLiteral(localizer.Get(L"installer_error_create_port")));
    psScript = ReplaceAll(psScript, L"__PRINTER_NAME__", ReplaceAll(entry.printerName, L"'", L"''"));
    psScript = ReplaceAll(psScript, L"__DRIVER_NAME__", ReplaceAll(entry.driverName, L"'", L"''"));
    psScript = ReplaceAll(psScript, L"__PORT_NAME__", ReplaceAll(entry.tcpPortName, L"'", L"''"));
    psScript = ReplaceAll(psScript, L"__HOST_NAME__", ReplaceAll(entry.hostName, L"'", L"''"));
    psScript = ReplaceAll(psScript, L"__HOST_IP__", ReplaceAll(entry.hostIp, L"'", L"''"));
    psScript = ReplaceAll(psScript, L"__PORT_NUMBER__", std::to_wstring(entry.port));
    psScript = ReplaceAll(psScript, L"__DRIVER_ARCHIVE_NAME__", ReplaceAll(entry.driverArchiveName, L"'", L"''"));
    psScript = ReplaceAll(psScript, L"__DRIVER_INF_NAME__", ReplaceAll(infName, L"'", L"''"));

    std::wostringstream batch;
    batch << L"@echo off\r\n";
    batch << L"rem " << kAppDisplayName << L" readable installer\r\n";
    batch << L"setlocal\r\n\r\n";
    batch << L"set \"SCRIPT_DIR=%~dp0\"\r\n";
    batch << L"set \"SELF=%~f0\"\r\n";
    batch << L"set \"PS1OUT=%TEMP%\\PrtEasyServer_Setup_%RANDOM%_%RANDOM%.ps1\"\r\n\r\n";
    batch << L"powershell.exe -NoProfile -ExecutionPolicy Bypass -Command \"$prefix = '#PS1# '; $lines = [System.IO.File]::ReadAllLines($env:SELF, [System.Text.Encoding]::UTF8); $ps = foreach ($line in $lines) { if ($line.StartsWith($prefix)) { $line.Substring($prefix.Length) } }; $utf8Bom = New-Object System.Text.UTF8Encoding -ArgumentList $true; [System.IO.File]::WriteAllLines($env:PS1OUT, [string[]]$ps, $utf8Bom)\"\r\n";
    batch << L"if errorlevel 1 (\r\n";
    batch << L"    echo " << localizer.Get(L"installer_extract_script_failed") << L"\r\n";
    batch << L"    pause\r\n";
    batch << L"    exit /b 1\r\n";
    batch << L")\r\n\r\n";
    batch << L"powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"%PS1OUT%\"\r\n";
    batch << L"set \"ERR=%ERRORLEVEL%\"\r\n\r\n";
    batch << L"del \"%PS1OUT%\" >nul 2>nul\r\n\r\n";
    batch << L"if not \"%ERR%\"==\"0\" (\r\n";
    batch << L"    echo " << localizer.Get(L"installer_batch_failed") << L"\r\n";
    batch << L"    pause\r\n";
    batch << L"    exit /b %ERR%\r\n";
    batch << L")\r\n\r\n";
    batch << L"endlocal\r\n";
    batch << L"exit /b 0\r\n\r\n";
    batch << L"# POWERSHELL_START - plain UTF-8 PowerShell lines follow\r\n";

    std::wistringstream lines(psScript);
    std::wstring line;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == L'\r') {
            line.pop_back();
        }
        batch << L"#PS1# " << line << L"\r\n";
    }

    return batch.str();
}

std::string PrinterServer::RenderWebPage() const {
    const AppConfig config = GetConfigCopy();
    LocalizationManager localizer;
    localizer.Initialize(config.language);

    const std::vector<WebPrinterEntry> entries = BuildWebEntries();
    const bool traditionalChinese = (localizer.GetCurrentLanguage() == L"tw");
    const std::string htmlLang = traditionalChinese ? "zh-Hant" : "en";
    const std::wstring hostNameWide = GetComputerNameShort();
    const std::wstring hostIpWide = GetLocalIPv4Address();
    const int webPort = GetWebPort();
    const std::wstring webEntryWide = webPort == 80 ? hostIpWide : (hostIpWide + L":" + std::to_wstring(webPort));
    const std::string hostName = HtmlEscape(WideToUtf8(hostNameWide));
    const std::string hostIp = HtmlEscape(WideToUtf8(hostIpWide));
    const std::string webEntry = HtmlEscape(WideToUtf8(webEntryWide));
    const std::string pageTitle = HtmlEscape(WideToUtf8(localizer.Get(L"web_title")));
    const std::string eyebrow = HtmlEscape(WideToUtf8(localizer.Get(L"web_eyebrow")));
    const std::string heading = HtmlEscape(WideToUtf8(localizer.Get(L"web_heading")));
    const std::string introServerPrefix = HtmlEscape(WideToUtf8(localizer.Get(L"web_intro_server_prefix")));
    const std::string introServerSuffix = HtmlEscape(WideToUtf8(localizer.Get(L"web_intro_server_suffix")));
    const std::string introDownload = HtmlEscape(WideToUtf8(localizer.Get(L"web_intro_download")));
    const std::string introFolder = HtmlEscape(WideToUtf8(localizer.Get(L"web_intro_folder")));
    const std::string manualPrefix = HtmlEscape(WideToUtf8(localizer.Get(L"web_manual_prefix")));
    const std::string manualOr = HtmlEscape(WideToUtf8(localizer.Get(L"web_manual_or")));
    const std::string manualRecommend = HtmlEscape(WideToUtf8(localizer.Get(L"web_manual_recommend")));
    const std::string accessLabel = HtmlEscape(WideToUtf8(localizer.Get(L"web_access_url")));
    const std::string serverHostLabel = HtmlEscape(WideToUtf8(localizer.Get(L"web_server_host")));
    const std::string countLabel = HtmlEscape(WideToUtf8(localizer.Get(L"web_available_count")));
    const std::string rawPortLabel = HtmlEscape(WideToUtf8(localizer.Get(L"web_raw_port")));
    const std::string downloadSetupLabel = HtmlEscape(WideToUtf8(localizer.Get(L"web_download_setup")));
    const std::string downloadDriverLabel = HtmlEscape(WideToUtf8(localizer.Get(L"web_download_driver")));
    const std::string footerNote = HtmlEscape(WideToUtf8(localizer.Get(L"web_footer_note")));
    const std::string footerVersion = HtmlEscape(WideToUtf8(localizer.Get(L"web_footer_version")));
    const std::string footerLatest = HtmlEscape(WideToUtf8(localizer.Get(L"web_footer_latest")));
    const std::string emptyTitle = HtmlEscape(WideToUtf8(localizer.Get(L"web_empty_title")));
    const std::string emptyBody = HtmlEscape(WideToUtf8(localizer.Get(L"web_empty_body")));
    const std::string versionText = HtmlEscape(WideToUtf8(std::wstring(L"V") + kAppVersion));
    const std::string githubUrl = "https://github.com/Terence0816/Windows-PrtEasyServer";

    std::ostringstream cards;
    if (entries.empty()) {
        cards << "<section class=\"card\"><h2>" << emptyTitle << "</h2><p>" << emptyBody << "</p></section>";
    } else {
        for (const WebPrinterEntry& entry : entries) {
            const std::wstring badgeText = FormatString(localizer.Get(L"web_printer_badge").c_str(), entry.index);
            cards << "<section class=\"card\">";
            cards << "<div class=\"badge\">" << HtmlEscape(WideToUtf8(badgeText)) << "</div>";
            cards << "<h2>" << HtmlEscape(WideToUtf8(entry.printerName)) << "</h2>";
            cards << "<p class=\"raw-line\"><strong>" << rawPortLabel << ":</strong> <span class=\"pill-inline\">" << entry.port << "</span></p>";
            cards << "<div class=\"actions\">";
            cards << "<a class=\"button-link\" href=\"/download/" << entry.index << ".bat\">" << downloadSetupLabel << "</a>";
            cards << "<a class=\"button-link secondary\" href=\"/driver/" << entry.index << ".zip\">" << downloadDriverLabel << "</a>";
            cards << "</div></section>";
        }
    }

    std::ostringstream html;
    html << "<!DOCTYPE html><html lang=\"" << htmlLang << "\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">";
    html << "<title>" << pageTitle << "</title>";
    html << "<style>"
            "body{margin:0;font-family:'Segoe UI',Arial,sans-serif;color:#173127;background:linear-gradient(150deg,#eff7ea,#f7fbff);}"
            ".page{max-width:1120px;margin:0 auto;padding:16px 0 28px;}"
            ".hero,.card{background:rgba(255,255,255,.94);border:1px solid #d7e1d4;border-radius:24px;box-shadow:0 16px 40px rgba(21,54,39,.12);}"
            ".hero{padding:28px 30px 26px;margin-bottom:26px;}"
            ".hero h1{margin:18px 0 18px;font-size:58px;line-height:1.08;letter-spacing:.01em;}"
            ".hero p{margin:0 0 12px;color:#527060;line-height:1.9;font-size:16px;}"
            ".pill-inline,.summary-pill,.badge{display:inline-flex;align-items:center;padding:6px 14px;border-radius:999px;background:rgba(45,133,89,.10);border:1px solid #cfe0d2;color:#14533d;}"
            ".badge{font-weight:700;margin-bottom:10px;}"
            ".summary-row{display:flex;flex-wrap:wrap;gap:10px;margin-top:18px;}"
            ".summary-pill{background:rgba(255,255,255,.92);box-shadow:0 6px 14px rgba(21,54,39,.08);color:#234c39;}"
            ".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(320px,1fr));gap:18px;}"
            ".card{padding:22px 22px 20px;}"
            ".card h2{margin:8px 0 14px;font-size:26px;line-height:1.3;}"
            ".card p{margin:0;color:#234c39;font-size:16px;line-height:1.8;}"
            ".raw-line{margin-top:8px;}"
            "a{color:#0f6c8b;}"
            ".button-link{display:flex;justify-content:center;align-items:center;text-decoration:none;font-weight:700;padding:14px 16px;border-radius:14px;background:#267848;color:#fff;box-sizing:border-box;}"
            ".button-link.secondary{background:#4ca067;}"
            ".actions{display:grid;gap:10px;margin-top:16px;}"
            ".footer{padding:18px 4px 0;color:#4f6d5e;font-size:15px;line-height:1.9;}"
            ".footer p{margin:0 0 4px;}"
            ".footer a{color:#0f6c8b;text-decoration:underline;font-weight:600;}"
            "@media (max-width:720px){.page{padding:12px 12px 24px;}.hero{padding:22px 20px;}.hero h1{font-size:40px;}.grid{grid-template-columns:1fr;}}"
            "</style></head><body><main class=\"page\">";
    html << "<section class=\"hero\"><div class=\"badge\">" << eyebrow << "</div><h1>" << heading << "</h1>";
    html << "<p>" << introServerPrefix << " <span class=\"pill-inline\">" << hostName << "</span> " << introServerSuffix << "</p>";
    html << "<p>" << introDownload << "</p>";
    html << "<p>" << introFolder << "</p>";
    html << "<p>" << manualPrefix << " <span class=\"pill-inline\">" << hostName << "</span> " << manualOr << " <span class=\"pill-inline\">" << hostIp << "</span></p>";
    html << "<p>" << manualRecommend << "</p>";
    html << "<div class=\"summary-row\">";
    html << "<span class=\"summary-pill\">" << serverHostLabel << ": " << hostName << "</span>";
    html << "<span class=\"summary-pill\">" << accessLabel << ": " << webEntry << "</span>";
    html << "<span class=\"summary-pill\">" << countLabel << ": " << entries.size() << "</span>";
    html << "</div>";
    html << "</section>";
    html << "<section class=\"grid\">" << cards.str() << "</section>";
    html << "<section class=\"footer\">";
    html << "<p>" << footerNote << "</p>";
    html << "<p>" << footerVersion << " " << versionText << " " << footerLatest << " <a href=\"" << githubUrl << "\">" << githubUrl << "</a></p>";
    html << "</section></main></body></html>";
    return html.str();
}

bool PrinterServer::TestConnection(const std::wstring& host, int port, const std::string* payload, std::wstring* resultLog) {
    addrinfoW hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    addrinfoW* results = nullptr;
    const std::wstring portText = std::to_wstring(port);
    if (::GetAddrInfoW(host.c_str(), portText.c_str(), &hints, &results) != 0) {
        if (resultLog) {
            *resultLog = L"DNS or address resolution failed.";
        }
        return false;
    }

    SOCKET client = INVALID_SOCKET;
    bool connected = false;
    for (addrinfoW* item = results; item != nullptr; item = item->ai_next) {
        client = ::socket(item->ai_family, item->ai_socktype, item->ai_protocol);
        if (client == INVALID_SOCKET) {
            continue;
        }
        if (::connect(client, item->ai_addr, static_cast<int>(item->ai_addrlen)) == 0) {
            connected = true;
            break;
        }
        ::closesocket(client);
        client = INVALID_SOCKET;
    }
    ::FreeAddrInfoW(results);

    if (!connected || client == INVALID_SOCKET) {
        if (resultLog) {
            *resultLog = L"Connection failed.";
        }
        return false;
    }

    if (payload != nullptr && !payload->empty()) {
        if (!SendAll(client, payload->data(), payload->size())) {
            ::closesocket(client);
            if (resultLog) {
                *resultLog = L"Connected, but sending data failed.";
            }
            return false;
        }
        if (resultLog) {
            *resultLog = FormatString(L"Connected and sent %u bytes.", static_cast<unsigned int>(payload->size()));
        }
    } else if (resultLog) {
        *resultLog = L"TCP connection successful.";
    }

    ::closesocket(client);
    return true;
}

bool PrinterServer::AddToStartup(std::wstring* message) const {
    HKEY keyHandle = nullptr;
    const LONG status = ::RegOpenKeyExW(HKEY_CURRENT_USER,
                                        L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                                        0,
                                        KEY_SET_VALUE,
                                        &keyHandle);
    if (status != ERROR_SUCCESS) {
        if (message) {
            *message = L"Unable to open the Run registry key.";
        }
        return false;
    }

    const std::wstring command = L"\"" + GetExecutablePath() + L"\" --autostart";
    for (const std::wstring& valueName : GetStartupValueNames()) {
        if (valueName != kStartupValueName) {
            ::RegDeleteValueW(keyHandle, valueName.c_str());
        }
    }

    const LONG writeStatus = ::RegSetValueExW(keyHandle,
                                              kStartupValueName,
                                              0,
                                              REG_SZ,
                                              reinterpret_cast<const BYTE*>(command.c_str()),
                                              static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t)));
    ::RegCloseKey(keyHandle);

    if (writeStatus == ERROR_SUCCESS) {
        if (message) {
            *message = L"Startup entry added.";
        }
        return true;
    }

    if (message) {
        *message = L"Failed to save the startup entry.";
    }
    return false;
}

bool PrinterServer::RemoveFromStartup(std::wstring* message) const {
    HKEY keyHandle = nullptr;
    const LONG status = ::RegOpenKeyExW(HKEY_CURRENT_USER,
                                        L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                                        0,
                                        KEY_SET_VALUE,
                                        &keyHandle);
    if (status != ERROR_SUCCESS) {
        if (message) {
            *message = L"Unable to open the Run registry key.";
        }
        return false;
    }

    LONG deleteStatus = ERROR_FILE_NOT_FOUND;
    for (const std::wstring& valueName : GetStartupValueNames()) {
        const LONG result = ::RegDeleteValueW(keyHandle, valueName.c_str());
        if (result == ERROR_SUCCESS) {
            deleteStatus = ERROR_SUCCESS;
        } else if (deleteStatus == ERROR_FILE_NOT_FOUND) {
            deleteStatus = result;
        }
    }
    ::RegCloseKey(keyHandle);

    if (deleteStatus == ERROR_SUCCESS || deleteStatus == ERROR_FILE_NOT_FOUND) {
        if (message) {
            *message = L"Startup entry removed.";
        }
        return true;
    }

    if (message) {
        *message = L"Failed to remove the startup entry.";
    }
    return false;
}

bool PrinterServer::IsStartupEnabled(std::wstring* commandLine) const {
    for (const std::wstring& valueName : GetStartupValueNames()) {
        const std::wstring value = GetRegistryStringValue(HKEY_CURRENT_USER,
                                                          L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                                                          valueName);
        if (!Trim(value).empty()) {
            if (commandLine) {
                *commandLine = value;
            }
            return true;
        }
    }
    if (commandLine) {
        commandLine->clear();
    }
    return false;
}
