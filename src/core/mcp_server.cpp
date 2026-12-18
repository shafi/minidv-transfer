#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wincodec.h>
#include <wincrypt.h>
#include <objbase.h>

#include "mcp_server.h"
#include "capture_controller.h"
#include "vhs_capture.h"
#include "avi_writer.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <map>
#include <sstream>

namespace dv {

namespace {

std::string WideToUtf8Mcp(const std::wstring& ws) {
    if (ws.empty()) return {};
    int sz = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    std::string out(sz > 0 ? sz : 0, '\0');
    if (sz > 0) WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), &out[0], sz, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWideMcp(const std::string& s) {
    if (s.empty()) return {};
    int sz = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(sz > 0 ? sz : 0, L'\0');
    if (sz > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &out[0], sz);
    return out;
}

std::string JsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                out += buf;
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    return out;
}

std::string Base64EncodeMcp(const uint8_t* data, size_t len) {
    if (!data || len == 0) return {};
    DWORD req = 0;
    if (!CryptBinaryToStringA(data, static_cast<DWORD>(len), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &req) || req == 0) {
        return {};
    }
    std::string out(req, '\0');
    if (!CryptBinaryToStringA(data, static_cast<DWORD>(len), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, &out[0], &req)) {
        return {};
    }
    if (!out.empty() && out.back() == '\0') out.pop_back();
    return out;
}

// Compact recursive-descent JSON parser for JSON-RPC 2.0 requests
struct JsonVal {
    enum class Type { Null, Bool, Number, String, Array, Object } type = Type::Null;
    bool boolVal = false;
    double numVal = 0.0;
    std::string strVal;
    std::vector<JsonVal> arrVal;
    std::map<std::string, JsonVal> objVal;
    std::string rawSlice;

    bool IsObject() const { return type == Type::Object; }
    bool Has(const std::string& k) const { return type == Type::Object && objVal.find(k) != objVal.end(); }
    const JsonVal* Get(const std::string& k) const {
        if (type != Type::Object) return nullptr;
        auto it = objVal.find(k);
        return (it != objVal.end()) ? &it->second : nullptr;
    }
    std::string AsString(const std::string& def = {}) const {
        return (type == Type::String) ? strVal : def;
    }
    bool AsBool(bool def = false) const {
        return (type == Type::Bool) ? boolVal : def;
    }
    int AsInt(int def = 0) const {
        return (type == Type::Number) ? static_cast<int>(std::llround(numVal)) : def;
    }
};

class JsonParser {
public:
    explicit JsonParser(std::string src) : s_(std::move(src)) {}

    bool Parse(JsonVal& out) {
        SkipWs();
        return ParseValue(out, 0);
    }

private:
    void SkipWs() {
        while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\r' || s_[pos_] == '\n')) {
            pos_++;
        }
    }

    bool ParseValue(JsonVal& out, int depth) {
        if (depth > 32) return false;
        SkipWs();
        if (pos_ >= s_.size()) return false;
        size_t startPos = pos_;
        char c = s_[pos_];

        if (c == '{') {
            out.type = JsonVal::Type::Object;
            pos_++;
            SkipWs();
            if (pos_ < s_.size() && s_[pos_] == '}') {
                pos_++;
                out.rawSlice = s_.substr(startPos, pos_ - startPos);
                return true;
            }
            while (pos_ < s_.size()) {
                SkipWs();
                std::string key;
                if (!ParseString(key)) return false;
                SkipWs();
                if (pos_ >= s_.size() || s_[pos_] != ':') return false;
                pos_++;
                JsonVal val;
                if (!ParseValue(val, depth + 1)) return false;
                out.objVal[std::move(key)] = std::move(val);
                SkipWs();
                if (pos_ < s_.size() && s_[pos_] == ',') { pos_++; continue; }
                if (pos_ < s_.size() && s_[pos_] == '}') {
                    pos_++;
                    out.rawSlice = s_.substr(startPos, pos_ - startPos);
                    return true;
                }
                return false;
            }
            return false;
        }
        if (c == '[') {
            out.type = JsonVal::Type::Array;
            pos_++;
            SkipWs();
            if (pos_ < s_.size() && s_[pos_] == ']') {
                pos_++;
                out.rawSlice = s_.substr(startPos, pos_ - startPos);
                return true;
            }
            while (pos_ < s_.size()) {
                JsonVal item;
                if (!ParseValue(item, depth + 1)) return false;
                out.arrVal.push_back(std::move(item));
                SkipWs();
                if (pos_ < s_.size() && s_[pos_] == ',') { pos_++; continue; }
                if (pos_ < s_.size() && s_[pos_] == ']') {
                    pos_++;
                    out.rawSlice = s_.substr(startPos, pos_ - startPos);
                    return true;
                }
                return false;
            }
            return false;
        }
        if (c == '"') {
            out.type = JsonVal::Type::String;
            if (!ParseString(out.strVal)) return false;
            out.rawSlice = s_.substr(startPos, pos_ - startPos);
            return true;
        }
        if (s_.compare(pos_, 4, "true") == 0) {
            out.type = JsonVal::Type::Bool;
            out.boolVal = true;
            pos_ += 4;
            out.rawSlice = "true";
            return true;
        }
        if (s_.compare(pos_, 5, "false") == 0) {
            out.type = JsonVal::Type::Bool;
            out.boolVal = false;
            pos_ += 5;
            out.rawSlice = "false";
            return true;
        }
        if (s_.compare(pos_, 4, "null") == 0) {
            out.type = JsonVal::Type::Null;
            pos_ += 4;
            out.rawSlice = "null";
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            out.type = JsonVal::Type::Number;
            char* endPtr = nullptr;
            out.numVal = std::strtod(s_.c_str() + pos_, &endPtr);
            if (endPtr == s_.c_str() + pos_) return false;
            pos_ = static_cast<size_t>(endPtr - s_.c_str());
            out.rawSlice = s_.substr(startPos, pos_ - startPos);
            return true;
        }
        return false;
    }

    bool ParseString(std::string& out) {
        if (pos_ >= s_.size() || s_[pos_] != '"') return false;
        pos_++;
        out.clear();
        while (pos_ < s_.size()) {
            char c = s_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= s_.size()) return false;
                char e = s_[pos_++];
                switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u':
                    if (pos_ + 4 <= s_.size()) {
                        unsigned int cp = 0;
                        if (sscanf_s(s_.substr(pos_, 4).c_str(), "%x", &cp) == 1) {
                            if (cp < 0x80) out.push_back(static_cast<char>(cp));
                            else if (cp < 0x800) {
                                out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                            } else {
                                out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                            }
                        }
                        pos_ += 4;
                    }
                    break;
                default: out.push_back(e); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    std::string s_;
    size_t pos_ = 0;
};

std::string ToLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool DecodeHttpChunked(const std::string& raw, std::string& outBody) {
    outBody.clear();
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t lineEnd = raw.find("\r\n", pos);
        if (lineEnd == std::string::npos) return false;
        std::string hexLen = raw.substr(pos, lineEnd - pos);
        auto semi = hexLen.find(';');
        if (semi != std::string::npos) hexLen = hexLen.substr(0, semi);
        size_t chunkLen = 0;
        try { chunkLen = std::stoull(hexLen, nullptr, 16); } catch (...) { return false; }
        pos = lineEnd + 2;
        if (chunkLen == 0) return true;
        if (pos + chunkLen > raw.size()) return false;
        outBody.append(raw, pos, chunkLen);
        pos += chunkLen;
        if (pos + 2 <= raw.size() && raw[pos] == '\r' && raw[pos + 1] == '\n') pos += 2;
    }
    return false;
}

std::string ProcAmpInfoJson(const VhsProcAmpInfo& info) {
    std::ostringstream oss;
    oss << "{\"supported\":" << (info.supported ? "true" : "false")
        << ",\"min\":" << info.minVal
        << ",\"max\":" << info.maxVal
        << ",\"step\":" << info.stepVal
        << ",\"default\":" << info.defaultVal
        << ",\"current\":" << info.currentVal << "}";
    return oss.str();
}

} // namespace

bool EncodeBgraToPng(const uint8_t* bgra, int width, int height, std::vector<uint8_t>& outPng) {
    outPng.clear();
    if (!bgra || width <= 0 || height <= 0) return false;

    IWICImagingFactory* factory = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&factory));
    if (FAILED(hr) || !factory) return false;

    IStream* stream = nullptr;
    IWICBitmapEncoder* encoder = nullptr;
    IWICBitmapFrameEncode* frame = nullptr;
    IPropertyBag2* props = nullptr;

    bool ok = false;
    do {
        if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) || !stream) break;
        if (FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) || !encoder) break;
        if (FAILED(encoder->Initialize(stream, WICBitmapEncoderNoCache))) break;
        if (FAILED(encoder->CreateNewFrame(&frame, &props)) || !frame) break;
        if (FAILED(frame->Initialize(props))) break;
        if (FAILED(frame->SetSize(static_cast<UINT>(width), static_cast<UINT>(height)))) break;

        WICPixelFormatGUID pixFmt = GUID_WICPixelFormat32bppBGRA;
        if (FAILED(frame->SetPixelFormat(&pixFmt))) break;

        const UINT stride = static_cast<UINT>(width) * 4;
        const UINT bufSize = stride * static_cast<UINT>(height);
        if (FAILED(frame->WritePixels(static_cast<UINT>(height), stride, bufSize,
                                      const_cast<BYTE*>(bgra)))) break;
        if (FAILED(frame->Commit())) break;
        if (FAILED(encoder->Commit())) break;

        HGLOBAL hg = nullptr;
        if (FAILED(GetHGlobalFromStream(stream, &hg)) || !hg) break;
        SIZE_T sz = GlobalSize(hg);
        void* locked = GlobalLock(hg);
        if (locked && sz > 0) {
            outPng.assign(static_cast<const uint8_t*>(locked), static_cast<const uint8_t*>(locked) + sz);
            GlobalUnlock(hg);
            ok = true;
        }
    } while (false);

    if (props) props->Release();
    if (frame) frame->Release();
    if (encoder) encoder->Release();
    if (stream) stream->Release();
    factory->Release();
    return ok;
}

FrameSignalStats AnalyzeBgraSignal(const uint8_t* bgra, int width, int height) {
    FrameSignalStats st{};
    st.width = width;
    st.height = height;
    if (!bgra || width < 16 || height < 16) return st;

    // Sample inner 85% region (avoiding VHS bottom head-switching overscan mask & black edges)
    const int x0 = (width * 3) / 40;
    const int x1 = width - x0;
    const int y0 = (height * 3) / 40;
    const int y1 = height - y0;

    std::array<uint64_t, 256> lumaHist{};
    uint64_t count = 0;
    uint64_t sumLuma = 0;
    uint64_t sumR = 0, sumG = 0, sumB = 0;
    uint64_t clippedWhite = 0;
    uint64_t crushedBlack = 0;
    double sumSat = 0.0;
    uint64_t overSat = 0;

    for (int y = y0; y < y1; y += 2) {
        const uint8_t* row = bgra + static_cast<size_t>(y) * width * 4;
        for (int x = x0; x < x1; x += 2) {
            int b = row[x * 4 + 0];
            int g = row[x * 4 + 1];
            int r = row[x * 4 + 2];

            int luma = std::clamp((77 * r + 150 * g + 29 * b) >> 8, 0, 255);
            lumaHist[static_cast<size_t>(luma)]++;
            sumLuma += static_cast<uint64_t>(luma);
            sumR += static_cast<uint64_t>(r);
            sumG += static_cast<uint64_t>(g);
            sumB += static_cast<uint64_t>(b);
            if (luma >= 250) clippedWhite++;
            if (luma <= 8) crushedBlack++;

            int maxC = std::max({ r, g, b });
            int minC = std::min({ r, g, b });
            double sat = (maxC > 0) ? (static_cast<double>(maxC - minC) / static_cast<double>(maxC)) : 0.0;
            sumSat += sat;
            if (sat >= 0.85 && maxC >= 64) overSat++;
            count++;
        }
    }

    if (count == 0) return st;
    double inv = 1.0 / static_cast<double>(count);
    st.avgLuma = static_cast<double>(sumLuma) * inv;
    st.avgR = static_cast<double>(sumR) * inv;
    st.avgG = static_cast<double>(sumG) * inv;
    st.avgB = static_cast<double>(sumB) * inv;
    st.clippedWhitePct = static_cast<double>(clippedWhite) * 100.0 * inv;
    st.crushedBlackPct = static_cast<double>(crushedBlack) * 100.0 * inv;
    st.avgSaturation = sumSat * inv;
    st.oversaturatedPct = static_cast<double>(overSat) * 100.0 * inv;

    uint64_t p05Target = count / 20;
    uint64_t p95Target = (count * 19) / 20;
    uint64_t acc = 0;
    bool got05 = false;
    for (int i = 0; i < 256; ++i) {
        acc += lumaHist[static_cast<size_t>(i)];
        if (!got05 && acc >= p05Target) { st.p05Luma = i; got05 = true; }
        if (acc >= p95Target) { st.p95Luma = i; break; }
    }
    return st;
}

McpServer::McpServer(
    CaptureController& dvController,
    VhsCaptureController& vhsController,
    std::function<CaptureMode()> getActiveTab,
    std::function<void()> onUiChanged)
    : dvController_(dvController)
    , vhsController_(vhsController)
    , getActiveTab_(std::move(getActiveTab))
    , onUiChanged_(std::move(onUiChanged))
{
}

McpServer::~McpServer() {
    Stop();
}

std::wstring McpServer::EndpointUrl() const {
    return L"http://127.0.0.1:" + std::to_wstring(port_.load()) + L"/mcp";
}

bool McpServer::Start(int port) {
    Stop();

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        WSACleanup();
        return false;
    }

    int opt = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(static_cast<u_short>(std::clamp(port, 1024, 65535)));

    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        listen(s, 8) != 0) {
        closesocket(s);
        WSACleanup();
        return false;
    }

    port_.store(std::clamp(port, 1024, 65535));
    listenSock_ = static_cast<uintptr_t>(s);
    stopRequested_.store(false);
    running_.store(true);
    serverThread_ = std::thread(&McpServer::ServerLoop, this);
    return true;
}

void McpServer::Stop() {
    stopRequested_.store(true);
    if (serverThread_.joinable()) serverThread_.join();
    if (listenSock_ != ~uintptr_t(0)) {
        closesocket(static_cast<SOCKET>(listenSock_));
        listenSock_ = ~uintptr_t(0);
    }
    if (running_.exchange(false)) {
        WSACleanup();
    }
}

void McpServer::ServerLoop() {
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    while (!stopRequested_.load()) {
        SOCKET ls = static_cast<SOCKET>(listenSock_);
        if (ls == INVALID_SOCKET) break;

        fd_set readSet{};
        FD_ZERO(&readSet);
        FD_SET(ls, &readSet);
        timeval tv{ 0, 150000 }; // 150ms poll
        int sel = select(0, &readSet, nullptr, nullptr, &tv);
        if (sel <= 0) continue;

        SOCKET cs = accept(ls, nullptr, nullptr);
        if (cs == INVALID_SOCKET) continue;
        HandleClientSocket(static_cast<uintptr_t>(cs));
    }

    if (SUCCEEDED(hrCo)) CoUninitialize();
}

void McpServer::HandleClientSocket(uintptr_t clientSock) {
    SOCKET cs = static_cast<SOCKET>(clientSock);
    DWORD timeoutMs = 4000;
    setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
    setsockopt(cs, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));

    std::string reqBuf;
    char tmp[8192];
    size_t headerEnd = std::string::npos;
    while (reqBuf.size() < 2 * 1024 * 1024) {
        int n = recv(cs, tmp, sizeof(tmp), 0);
        if (n <= 0) break;
        reqBuf.append(tmp, static_cast<size_t>(n));
        headerEnd = reqBuf.find("\r\n\r\n");
        if (headerEnd != std::string::npos) break;
    }

    auto sendHttp = [&](int code, const char* statusText, const char* contentType,
                        const std::string& body, const char* extraHeaders = "") {
        std::ostringstream hdr;
        hdr << "HTTP/1.1 " << code << " " << statusText << "\r\n"
            << "Access-Control-Allow-Origin: *\r\n"
            << "Access-Control-Allow-Methods: GET, POST, DELETE, OPTIONS\r\n"
            << "Access-Control-Allow-Headers: Content-Type, Accept, Mcp-Session-Id, Mcp-Protocol-Version\r\n"
            << "Cache-Control: no-cache\r\n"
            << "Connection: close\r\n";
        if (extraHeaders && extraHeaders[0] != '\0') hdr << extraHeaders;
        if (contentType && contentType[0] != '\0') hdr << "Content-Type: " << contentType << "\r\n";
        hdr << "Content-Length: " << body.size() << "\r\n\r\n";
        std::string hdrStr = hdr.str();
        send(cs, hdrStr.data(), static_cast<int>(hdrStr.size()), 0);
        size_t sent = 0;
        while (sent < body.size()) {
            int chunk = static_cast<int>(std::min<size_t>(body.size() - sent, 65536));
            int s = send(cs, body.data() + sent, chunk, 0);
            if (s <= 0) break;
            sent += static_cast<size_t>(s);
        }
    };

    if (headerEnd == std::string::npos) {
        closesocket(cs);
        return;
    }

    std::string headerBlock = reqBuf.substr(0, headerEnd);
    std::string body = reqBuf.substr(headerEnd + 4);

    std::istringstream hss(headerBlock);
    std::string reqLine;
    std::getline(hss, reqLine);
    if (!reqLine.empty() && reqLine.back() == '\r') reqLine.pop_back();

    std::string method, target;
    {
        std::istringstream rl(reqLine);
        rl >> method >> target;
    }
    auto qPos = target.find('?');
    if (qPos != std::string::npos) target = target.substr(0, qPos);

    size_t contentLength = 0;
    bool chunked = false;
    std::string line;
    while (std::getline(hss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto col = line.find(':');
        if (col == std::string::npos) continue;
        std::string k = ToLowerAscii(line.substr(0, col));
        std::string v = line.substr(col + 1);
        size_t first = v.find_first_not_of(" \t");
        if (first != std::string::npos) v = v.substr(first);
        if (k == "content-length") {
            try { contentLength = std::min<size_t>(std::stoull(v), 2 * 1024 * 1024); } catch (...) {}
        } else if (k == "transfer-encoding" && ToLowerAscii(v).find("chunked") != std::string::npos) {
            chunked = true;
        }
    }

    if (chunked) {
        while (body.find("0\r\n\r\n") == std::string::npos && body.size() < 2 * 1024 * 1024) {
            int n = recv(cs, tmp, sizeof(tmp), 0);
            if (n <= 0) break;
            body.append(tmp, static_cast<size_t>(n));
        }
        std::string decoded;
        if (DecodeHttpChunked(body, decoded)) body = std::move(decoded);
    } else if (contentLength > body.size()) {
        while (body.size() < contentLength) {
            int n = recv(cs, tmp, sizeof(tmp), 0);
            if (n <= 0) break;
            body.append(tmp, static_cast<size_t>(n));
        }
        if (body.size() > contentLength) body.resize(contentLength);
    }

    if (method == "OPTIONS") {
        sendHttp(204, "No Content", "", "");
    } else if (method == "GET" && target == "/health") {
        std::string hJson = "{\"status\":\"ok\",\"app\":\"MiniDV Transfer\",\"mcpEndpoint\":\"/mcp\"}";
        sendHttp(200, "OK", "application/json", hJson);
    } else if (method == "GET" && target == "/screenshot.png") {
        PreviewImage pv;
        uint64_t ver = 0;
        bool hasFrame = false;
        if (getActiveTab_ && getActiveTab_() == CaptureMode::VhsCapture) {
            hasFrame = vhsController_.CopyLatestPreview(pv, ver);
            if (!hasFrame) hasFrame = dvController_.CopyLatestPreview(pv, ver);
        } else {
            hasFrame = dvController_.CopyLatestPreview(pv, ver);
            if (!hasFrame) hasFrame = vhsController_.CopyLatestPreview(pv, ver);
        }
        std::vector<uint8_t> png;
        if (hasFrame && EncodeBgraToPng(pv.bgra.data(), pv.width, pv.height, png)) {
            std::string pngStr(reinterpret_cast<const char*>(png.data()), png.size());
            sendHttp(200, "OK", "image/png", pngStr);
        } else {
            sendHttp(404, "Not Found", "application/json",
                "{\"error\":\"No live video preview frame available yet. Start monitor or press play on VCR/camcorder.\"}");
        }
    } else if (method == "GET" && target == "/mcp") {
        sendHttp(405, "Method Not Allowed", "text/plain", "", "Allow: POST, DELETE, OPTIONS\r\n");
    } else if (method == "DELETE" && target == "/mcp") {
        sendHttp(200, "OK", "application/json", "{\"closed\":true}");
    } else if (method == "POST" && (target == "/mcp" || target == "/")) {
        int httpCode = 200;
        bool emptyBody = false;
        std::string resp = HandleMcpJsonRpc(body, httpCode, emptyBody);
        const char* statusTxt = (httpCode == 202) ? "Accepted" : (httpCode == 400 ? "Bad Request" : "OK");
        sendHttp(httpCode, statusTxt, emptyBody ? "" : "application/json", resp, "Mcp-Session-Id: minidv-transfer-1\r\n");
    } else {
        sendHttp(404, "Not Found", "application/json", "{\"error\":\"Not found\"}");
    }

    closesocket(cs);
}

std::string McpServer::HandleMcpJsonRpc(const std::string& body, int& outHttpCode, bool& outEmptyBody) {
    outHttpCode = 200;
    outEmptyBody = false;

    JsonVal req;
    JsonParser parser(body);
    if (!parser.Parse(req) || !req.IsObject()) {
        outHttpCode = 400;
        return "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32700,\"message\":\"Parse error\"}}";
    }

    const JsonVal* idNode = req.Get("id");
    std::string idJson = idNode ? idNode->rawSlice : "null";
    std::string method = req.Get("method") ? req.Get("method")->AsString() : "";

    // Notification (no id field) -> 202 Accepted per MCP Streamable HTTP
    if (!idNode || method.rfind("notifications/", 0) == 0) {
        outHttpCode = 202;
        outEmptyBody = true;
        return {};
    }

    if (method == "initialize") {
        std::ostringstream oss;
        oss << "{\"jsonrpc\":\"2.0\",\"id\":" << idJson << ",\"result\":{"
            << "\"protocolVersion\":\"2025-03-26\","
            << "\"capabilities\":{\"tools\":{\"listChanged\":false}},"
            << "\"serverInfo\":{\"name\":\"minidv-transfer\",\"version\":\"1.1.0\"},"
            << "\"instructions\":\"MiniDV Transfer live video & VHS capture calibration server. "
            << "Use get_video_screenshot to view the current live preview PNG and objective luma/saturation metrics, "
            << "and use adjust_vhs_picture to fix over-bright or over-saturated VHS video live.\"}}";
        return oss.str();
    }

    if (method == "ping") {
        return "{\"jsonrpc\":\"2.0\",\"id\":" + idJson + ",\"result\":{}}";
    }

    if (method == "tools/list") {
        return "{\"jsonrpc\":\"2.0\",\"id\":" + idJson + ",\"result\":" + BuildToolsListResult() + "}";
    }

    if (method == "tools/call") {
        const JsonVal* params = req.Get("params");
        std::string toolName = (params && params->Get("name")) ? params->Get("name")->AsString() : "";
        const JsonVal* argsNode = params ? params->Get("arguments") : nullptr;
        std::string argsJson = argsNode ? argsNode->rawSlice : "{}";

        bool isErr = false;
        std::string resultJson = ExecuteToolCall(toolName, argsJson, isErr);
        return "{\"jsonrpc\":\"2.0\",\"id\":" + idJson + ",\"result\":" + resultJson + "}";
    }

    return "{\"jsonrpc\":\"2.0\",\"id\":" + idJson +
           ",\"error\":{\"code\":-32601,\"message\":\"Method not found: " + JsonEscape(method) + "\"}}";
}

std::string McpServer::BuildToolsListResult() const {
    return R"({
  "tools": [
    {
      "name": "get_app_status",
      "description": "Returns the current tab, active VHS & DV capture status, video/audio devices, picture settings (color range, brightness, contrast, saturation, hue, deinterlace, overscan mask), and USB converter hardware IAMVideoProcAmp ranges.",
      "inputSchema": {
        "type": "object",
        "properties": {}
      }
    },
    {
      "name": "get_video_screenshot",
      "description": "Captures a PNG screenshot of the live video frame from the app along with objective brightness, highlight clipping, shadow crush, and color saturation telemetry.",
      "inputSchema": {
        "type": "object",
        "properties": {
          "source": {
            "type": "string",
            "enum": ["auto", "vhs", "dv"],
            "description": "Which capture preview to grab (default: auto based on active tab)."
          },
          "save_path": {
            "type": "string",
            "description": "Optional Windows file path to also save the PNG screenshot on disk."
          },
          "include_image": {
            "type": "boolean",
            "description": "Include base64 PNG image content in response (default: true)."
          }
        }
      }
    },
    {
      "name": "adjust_vhs_picture",
      "description": "Live-adjusts VHS picture and color settings in the app (applied immediately to hardware USB converter IAMVideoProcAmp when supported, with automatic software fallback). Saves to settings.ini by default.",
      "inputSchema": {
        "type": "object",
        "properties": {
          "color_range": {
            "type": "string",
            "enum": ["full", "limited"],
            "description": "YUV-to-RGB decode range: full (0-255, default for most USB converters) or limited (TV 16-235)."
          },
          "brightness": {
            "type": "integer",
            "minimum": -50,
            "maximum": 50,
            "description": "Brightness adjustment (-50 to +50, 0 = default)."
          },
          "contrast": {
            "type": "integer",
            "minimum": -50,
            "maximum": 50,
            "description": "Contrast adjustment (-50 to +50, 0 = default)."
          },
          "saturation": {
            "type": "integer",
            "minimum": -50,
            "maximum": 50,
            "description": "Color saturation adjustment (-50 to +50, 0 = default)."
          },
          "hue": {
            "type": "integer",
            "minimum": -50,
            "maximum": 50,
            "description": "Hue / tint adjustment (-50 to +50, 0 = default)."
          },
          "deinterlace": {
            "type": "boolean",
            "description": "Enable or disable blend deinterlacing."
          },
          "overscan_mask": {
            "type": "boolean",
            "description": "Enable or disable masking of VHS bottom head-switching static and side borders."
          },
          "reset": {
            "type": "boolean",
            "description": "Reset brightness, contrast, saturation, and hue back to 0 before applying other arguments."
          },
          "save_config": {
            "type": "boolean",
            "description": "Persist settings to settings.ini (default: true)."
          }
        }
      }
    },
    {
      "name": "set_vhs_settings",
      "description": "Adjusts VHS hardware input/standard, scene auto-splitting, and monitoring state.",
      "inputSchema": {
        "type": "object",
        "properties": {
          "video_standard": {
            "type": "string",
            "enum": ["auto", "ntsc", "pal"]
          },
          "input_type": {
            "type": "string",
            "enum": ["composite", "svideo"]
          },
          "auto_split_scenes": {
            "type": "boolean"
          },
          "scene_sensitivity": {
            "type": "string",
            "enum": ["low", "medium", "high"]
          },
          "scene_min_seconds": {
            "type": "integer",
            "minimum": 1,
            "maximum": 300
          },
          "monitor_audio": {
            "type": "boolean"
          },
          "start_monitor": {
            "type": "boolean",
            "description": "If true, starts live USB/VCR preview monitor if not already active; if false, stops it."
          }
        }
      }
    },
    {
      "name": "list_vhs_devices",
      "description": "Refreshes and lists available USB VHS video capture devices and WinMM audio input devices.",
      "inputSchema": {
        "type": "object",
        "properties": {}
      }
    }
  ]
})";
}

std::string McpServer::BuildAppStatusJson() const {
    const auto& cfg = vhsController_.Config();
    VhsStats vs = vhsController_.GetStatsSnapshot();
    VhsProcAmpSnapshot pa = vhsController_.GetProcAmpSnapshot();
    CaptureStats ds = dvController_.GetStatsSnapshot();
    VhsVideoDevice vd = vhsController_.ActiveVideoDevice();
    VhsAudioDevice ad = vhsController_.ActiveAudioDevice();

    CaptureMode tab = getActiveTab_ ? getActiveTab_() : CaptureMode::OneClickPreservation;
    const char* tabName = "one_click";
    if (tab == CaptureMode::ClassicCapture) tabName = "classic";
    else if (tab == CaptureMode::RecordToDv) tabName = "record_to_dv";
    else if (tab == CaptureMode::AnalyzeAndSplit) tabName = "analyze";
    else if (tab == CaptureMode::VhsCapture) tabName = "vhs_capture";

    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2);
    oss << "{"
        << "\"activeTab\":\"" << tabName << "\","
        << "\"mcpEndpoint\":\"" << JsonEscape(WideToUtf8Mcp(EndpointUrl())) << "\","
        << "\"vhs\":{"
        << "\"isMonitoring\":" << (vs.isMonitoring ? "true" : "false") << ","
        << "\"isRecording\":" << (vs.isRunning ? "true" : "false") << ","
        << "\"signalLocked\":" << (vs.signalLocked ? "true" : "false") << ","
        << "\"blueScreenDetected\":" << (vs.blueScreenDetected ? "true" : "false") << ","
        << "\"width\":" << vs.width << ",\"height\":" << vs.height << ","
        << "\"fps\":" << vs.fps << ","
        << "\"pixelFormat\":\"" << JsonEscape(WideToUtf8Mcp(vs.pixelFormat)) << "\","
        << "\"videoDevice\":\"" << JsonEscape(WideToUtf8Mcp(vd.name)) << "\","
        << "\"audioDevice\":\"" << JsonEscape(WideToUtf8Mcp(ad.name)) << "\","
        << "\"hwProcAmpAvailable\":" << (vs.hwProcAmpAvailable ? "true" : "false") << ","
        << "\"pictureSettings\":{"
        << "\"colorRange\":\"" << (cfg.vhsColorRange == 0 ? "full" : "limited") << "\","
        << "\"brightness\":" << cfg.vhsBrightness << ","
        << "\"contrast\":" << cfg.vhsContrast << ","
        << "\"saturation\":" << cfg.vhsSaturation << ","
        << "\"hue\":" << cfg.vhsHue << ","
        << "\"deinterlace\":" << (cfg.vhsDeinterlace ? "true" : "false") << ","
        << "\"overscanMask\":" << (cfg.vhsOverscanMask ? "true" : "false")
        << "},"
        << "\"captureSettings\":{"
        << "\"videoStandard\":\"" << (cfg.vhsVideoStandard == 0 ? "auto" : (cfg.vhsVideoStandard == 1 ? "ntsc" : "pal")) << "\","
        << "\"inputType\":\"" << (cfg.vhsInputType == 0 ? "composite" : "svideo") << "\","
        << "\"autoSplitScenes\":" << (cfg.vhsAutoSplitScenes ? "true" : "false") << ","
        << "\"sceneSensitivity\":\"" << (cfg.vhsSceneSensitivity == 0 ? "low" : (cfg.vhsSceneSensitivity == 2 ? "high" : "medium")) << "\","
        << "\"sceneMinSeconds\":" << cfg.vhsSceneMinSeconds << ","
        << "\"monitorAudio\":" << (cfg.vhsMonitorAudio ? "true" : "false")
        << "},"
        << "\"hardwareProcAmp\":{"
        << "\"brightness\":" << ProcAmpInfoJson(pa.brightness) << ","
        << "\"contrast\":" << ProcAmpInfoJson(pa.contrast) << ","
        << "\"saturation\":" << ProcAmpInfoJson(pa.saturation) << ","
        << "\"hue\":" << ProcAmpInfoJson(pa.hue)
        << "}"
        << "},"
        << "\"dv\":{"
        << "\"isRunning\":" << (ds.isRunning ? "true" : "false") << ","
        << "\"capturedFrames\":" << ds.capturedFrames
        << "}"
        << "}";
    return oss.str();
}

std::string McpServer::CaptureSignalAndSettingsJson(
    const FrameSignalStats* st,
    const char* sourceName,
    const std::string& savedPath) const
{
    const auto& cfg = vhsController_.Config();
    VhsStats vs = vhsController_.GetStatsSnapshot();
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2);
    oss << "{"
        << "\"source\":\"" << sourceName << "\","
        << "\"hwProcAmpAvailable\":" << (vs.hwProcAmpAvailable ? "true" : "false") << ","
        << "\"settings\":{"
        << "\"colorRange\":\"" << (cfg.vhsColorRange == 0 ? "full" : "limited") << "\","
        << "\"brightness\":" << cfg.vhsBrightness << ","
        << "\"contrast\":" << cfg.vhsContrast << ","
        << "\"saturation\":" << cfg.vhsSaturation << ","
        << "\"hue\":" << cfg.vhsHue << ","
        << "\"deinterlace\":" << (cfg.vhsDeinterlace ? "true" : "false") << ","
        << "\"overscanMask\":" << (cfg.vhsOverscanMask ? "true" : "false")
        << "}";
    if (st) {
        oss << ",\"signalStats\":{"
            << "\"width\":" << st->width << ",\"height\":" << st->height << ","
            << "\"avgLuma\":" << st->avgLuma << ","
            << "\"p05Luma\":" << st->p05Luma << ","
            << "\"p95Luma\":" << st->p95Luma << ","
            << "\"clippedWhitePct\":" << st->clippedWhitePct << ","
            << "\"crushedBlackPct\":" << st->crushedBlackPct << ","
            << "\"avgSaturation\":" << st->avgSaturation << ","
            << "\"oversaturatedPct\":" << st->oversaturatedPct << ","
            << "\"avgR\":" << st->avgR << ",\"avgG\":" << st->avgG << ",\"avgB\":" << st->avgB
            << "}";
    }
    if (!savedPath.empty()) {
        oss << ",\"savedPath\":\"" << JsonEscape(savedPath) << "\"";
    }
    oss << "}";
    return oss.str();
}

std::string McpServer::ExecuteToolCall(const std::string& toolName, const std::string& argsJson, bool& outIsError) {
    outIsError = false;
    JsonVal args;
    JsonParser ap(argsJson.empty() ? "{}" : argsJson);
    if (!ap.Parse(args)) {
        outIsError = true;
        return "{\"content\":[{\"type\":\"text\",\"text\":\"Invalid tool arguments JSON.\"}],\"isError\":true}";
    }

    auto wrapText = [](const std::string& text, bool isErr) {
        return "{\"content\":[{\"type\":\"text\",\"text\":\"" + JsonEscape(text) + "\"}],\"isError\":" +
               (isErr ? "true" : "false") + "}";
    };

    if (toolName == "get_app_status") {
        return wrapText(BuildAppStatusJson(), false);
    }

    if (toolName == "list_vhs_devices") {
        vhsController_.RefreshDevices();
        auto vDevs = vhsController_.VideoDevices();
        auto aDevs = vhsController_.AudioDevices();
        auto activeV = vhsController_.ActiveVideoDevice();
        auto activeA = vhsController_.ActiveAudioDevice();

        std::ostringstream oss;
        oss << "{\"activeVideoId\":\"" << JsonEscape(WideToUtf8Mcp(activeV.id)) << "\","
            << "\"activeAudioWaveInId\":" << activeA.waveInId << ","
            << "\"videoDevices\":[";
        for (size_t i = 0; i < vDevs.size(); ++i) {
            if (i > 0) oss << ",";
            oss << "{\"id\":\"" << JsonEscape(WideToUtf8Mcp(vDevs[i].id)) << "\","
                << "\"name\":\"" << JsonEscape(WideToUtf8Mcp(vDevs[i].name)) << "\","
                << "\"isSimulator\":" << (vDevs[i].isSimulator ? "true" : "false") << "}";
        }
        oss << "],\"audioDevices\":[";
        for (size_t i = 0; i < aDevs.size(); ++i) {
            if (i > 0) oss << ",";
            oss << "{\"waveInId\":" << aDevs[i].waveInId << ","
                << "\"name\":\"" << JsonEscape(WideToUtf8Mcp(aDevs[i].name)) << "\","
                << "\"isSimulator\":" << (aDevs[i].isSimulator ? "true" : "false") << "}";
        }
        oss << "]}";
        return wrapText(oss.str(), false);
    }

    if (toolName == "get_video_screenshot") {
        std::string source = args.Get("source") ? args.Get("source")->AsString("auto") : "auto";
        std::string savePath = args.Get("save_path") ? args.Get("save_path")->AsString() : "";
        bool includeImage = args.Get("include_image") ? args.Get("include_image")->AsBool(true) : true;

        PreviewImage pv;
        uint64_t ver = 0;
        bool got = false;
        const char* usedSource = "vhs";

        auto tryGrab = [&](const std::string& srcMode) {
            if (srcMode == "vhs") {
                if (vhsController_.CopyLatestPreview(pv, ver)) { usedSource = "vhs"; return true; }
            } else if (srcMode == "dv") {
                if (dvController_.CopyLatestPreview(pv, ver)) { usedSource = "dv"; return true; }
            } else {
                bool preferVhs = (getActiveTab_ && getActiveTab_() == CaptureMode::VhsCapture) || vhsController_.IsMonitoring();
                if (preferVhs) {
                    if (vhsController_.CopyLatestPreview(pv, ver)) { usedSource = "vhs"; return true; }
                    if (dvController_.CopyLatestPreview(pv, ver)) { usedSource = "dv"; return true; }
                } else {
                    if (dvController_.CopyLatestPreview(pv, ver)) { usedSource = "dv"; return true; }
                    if (vhsController_.CopyLatestPreview(pv, ver)) { usedSource = "vhs"; return true; }
                }
            }
            return false;
        };

        for (int attempt = 0; attempt < 8 && !got; ++attempt) {
            got = tryGrab(source);
            if (!got) std::this_thread::sleep_for(std::chrono::milliseconds(45));
        }

        if (!got || pv.bgra.empty()) {
            outIsError = true;
            return wrapText("No live preview frame is available yet. Start USB Monitor / play your VCR or camcorder and try again.", true);
        }

        std::vector<uint8_t> png;
        if (!EncodeBgraToPng(pv.bgra.data(), pv.width, pv.height, png)) {
            outIsError = true;
            return wrapText("Failed to encode video frame as PNG.", true);
        }

        std::string savedActual;
        if (!savePath.empty()) {
            std::wstring wPath = Utf8ToWideMcp(savePath);
            auto slash = wPath.find_last_of(L"\\/");
            if (slash != std::wstring::npos) EnsureDirectoryExists(wPath.substr(0, slash));
            std::ofstream ofs(wPath, std::ios::binary | std::ios::trunc);
            if (ofs.is_open()) {
                ofs.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
                savedActual = savePath;
            }
        }

        FrameSignalStats st = AnalyzeBgraSignal(pv.bgra.data(), pv.width, pv.height);
        std::string infoJson = CaptureSignalAndSettingsJson(&st, usedSource, savedActual);

        std::ostringstream oss;
        oss << "{\"content\":[{\"type\":\"text\",\"text\":\"" << JsonEscape(infoJson) << "\"}";
        if (includeImage) {
            std::string b64 = Base64EncodeMcp(png.data(), png.size());
            oss << ",{\"type\":\"image\",\"data\":\"" << b64 << "\",\"mimeType\":\"image/png\"}";
        }
        oss << "],\"isError\":false}";
        return oss.str();
    }

    if (toolName == "adjust_vhs_picture") {
        auto& cfg = vhsController_.Config();
        if (args.Get("reset") && args.Get("reset")->AsBool(false)) {
            cfg.vhsBrightness = 0;
            cfg.vhsContrast = 0;
            cfg.vhsSaturation = 0;
            cfg.vhsHue = 0;
        }
        if (const auto* v = args.Get("color_range")) {
            std::string r = ToLowerAscii(v->AsString());
            if (r == "full") cfg.vhsColorRange = 0;
            else if (r == "limited") cfg.vhsColorRange = 1;
        }
        if (const auto* v = args.Get("brightness")) cfg.vhsBrightness = std::clamp(v->AsInt(cfg.vhsBrightness), -50, 50);
        if (const auto* v = args.Get("contrast"))   cfg.vhsContrast   = std::clamp(v->AsInt(cfg.vhsContrast), -50, 50);
        if (const auto* v = args.Get("saturation")) cfg.vhsSaturation = std::clamp(v->AsInt(cfg.vhsSaturation), -50, 50);
        if (const auto* v = args.Get("hue"))        cfg.vhsHue        = std::clamp(v->AsInt(cfg.vhsHue), -50, 50);
        if (const auto* v = args.Get("deinterlace"))   cfg.vhsDeinterlace   = v->AsBool(cfg.vhsDeinterlace);
        if (const auto* v = args.Get("overscan_mask")) cfg.vhsOverscanMask  = v->AsBool(cfg.vhsOverscanMask);

        bool saveCfg = args.Get("save_config") ? args.Get("save_config")->AsBool(true) : true;
        vhsController_.ApplyLiveSettings();
        if (saveCfg) cfg.Save(CaptureConfig::DefaultConfigPath());
        if (onUiChanged_) onUiChanged_();

        // Allow ~120ms for USB/Simulator pipeline to emit an updated adjusted frame before reading stats
        PreviewImage pv;
        uint64_t ver = 0;
        FrameSignalStats st{};
        bool hasStats = false;
        if (vhsController_.IsMonitoring()) {
            vhsController_.CopyLatestPreview(pv, ver);
            for (int i = 0; i < 6; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
                if (vhsController_.CopyLatestPreview(pv, ver)) {
                    st = AnalyzeBgraSignal(pv.bgra.data(), pv.width, pv.height);
                    hasStats = true;
                    break;
                }
            }
            if (!hasStats && !pv.bgra.empty()) {
                st = AnalyzeBgraSignal(pv.bgra.data(), pv.width, pv.height);
                hasStats = true;
            }
        }
        return wrapText(CaptureSignalAndSettingsJson(hasStats ? &st : nullptr, "vhs", ""), false);
    }

    if (toolName == "set_vhs_settings") {
        auto& cfg = vhsController_.Config();
        bool needRestart = false;

        if (const auto* v = args.Get("video_standard")) {
            std::string s = ToLowerAscii(v->AsString());
            int newStd = cfg.vhsVideoStandard;
            if (s == "auto") newStd = 0;
            else if (s == "ntsc") newStd = 1;
            else if (s == "pal") newStd = 2;
            if (newStd != cfg.vhsVideoStandard) { cfg.vhsVideoStandard = newStd; needRestart = true; }
        }
        if (const auto* v = args.Get("input_type")) {
            std::string s = ToLowerAscii(v->AsString());
            int newIn = cfg.vhsInputType;
            if (s == "composite") newIn = 0;
            else if (s == "svideo") newIn = 1;
            if (newIn != cfg.vhsInputType) { cfg.vhsInputType = newIn; needRestart = true; }
        }
        if (const auto* v = args.Get("auto_split_scenes")) {
            if (!vhsController_.IsRecording()) cfg.vhsAutoSplitScenes = v->AsBool(cfg.vhsAutoSplitScenes);
        }
        if (const auto* v = args.Get("scene_sensitivity")) {
            std::string s = ToLowerAscii(v->AsString());
            if (s == "low") cfg.vhsSceneSensitivity = 0;
            else if (s == "medium") cfg.vhsSceneSensitivity = 1;
            else if (s == "high") cfg.vhsSceneSensitivity = 2;
        }
        if (const auto* v = args.Get("scene_min_seconds")) {
            cfg.vhsSceneMinSeconds = std::clamp(v->AsInt(cfg.vhsSceneMinSeconds), 1, 300);
        }
        if (const auto* v = args.Get("monitor_audio")) {
            cfg.vhsMonitorAudio = v->AsBool(cfg.vhsMonitorAudio);
        }
        if (const auto* v = args.Get("start_monitor")) {
            bool want = v->AsBool(true);
            if (want) vhsController_.StartMonitor();
            else if (!vhsController_.IsRecording()) vhsController_.StopMonitor();
        } else if (needRestart) {
            vhsController_.RestartMonitorIfActive();
        }

        vhsController_.ApplyLiveSettings();
        cfg.Save(CaptureConfig::DefaultConfigPath());
        if (onUiChanged_) onUiChanged_();
        return wrapText(BuildAppStatusJson(), false);
    }

    outIsError = true;
    return wrapText("Unknown MCP tool: " + toolName, true);
}

} // namespace dv
