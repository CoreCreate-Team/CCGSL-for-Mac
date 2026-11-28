#include "pch.h"
#include "CCGSLRconClient.h"
#include "CCGSLCommon.h"
#include "CCGSLFileUtils.h"
#include "CCGSLLogger.h"
#include "CCGSLThreading.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <regex>
#include <thread>

#include <winsock2.h>
#include <ws2tcpip.h>

namespace ccgsl {

namespace {

bool s_wsaInited = false;

bool ensureWsa()
{
    if (s_wsaInited) {
        return true;
    }
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
        return false;
    }
    s_wsaInited = true;
    return true;
}

bool readFully(SOCKET s, char* buf, int len, int timeoutMs)
{
    int got = 0;
    while (got < len) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(s, &fds);
        timeval tv{ timeoutMs / 1000, (timeoutMs % 1000) * 1000 };
        const int sel = select(0, &fds, nullptr, nullptr, &tv);
        if (sel <= 0) {
            return false;
        }
        const int n = recv(s, buf + got, len - got, 0);
        if (n <= 0) {
            return false;
        }
        got += n;
    }
    return true;
}

// Source RCON packet: int32 size + int32 id + int32 type + body + \0\0
bool sendPacket(SOCKET s, int32_t id, int32_t type, const std::string& body, std::string* error)
{
    std::string payload(8, '\0');
    memcpy(payload.data(), &id, 4);
    memcpy(payload.data() + 4, &type, 4);
    payload += body;
    payload += std::string(2, '\0');
    const int32_t size = static_cast<int32_t>(payload.size());
    std::string packet(4, '\0');
    memcpy(packet.data(), &size, 4);
    packet += payload;
    if (send(s, packet.data(), static_cast<int>(packet.size()), 0) != static_cast<int>(packet.size())) {
        *error = "RCON 发送失败";
        return false;
    }
    return true;
}

bool recvPacket(SOCKET s, int32_t* id, int32_t* type, std::string* body, std::string* error,
                int timeoutMs = 5000)
{
    char sizeBuf[4];
    if (!readFully(s, sizeBuf, 4, timeoutMs)) {
        *error = "RCON 响应超时";
        return false;
    }
    int32_t size = 0;
    memcpy(&size, sizeBuf, 4);
    if (size < 10 || size > 1 << 20) {
        *error = "RCON 响应包异常";
        return false;
    }
    std::string data(size, '\0');
    if (!readFully(s, data.data(), size, timeoutMs)) {
        *error = "RCON 响应不完整";
        return false;
    }
    memcpy(id, data.data(), 4);
    memcpy(type, data.data() + 4, 4);
    *body = data.substr(8, data.size() - 10);
    return true;
}

std::vector<std::string> splitTrim(const std::string& s, char sep)
{
    std::vector<std::string> out;
    size_t start = 0;
    for (;;) {
        const size_t pos = s.find(sep, start);
        const std::string part = s.substr(start, pos == std::string::npos ? std::string::npos : pos - start);
        out.push_back(trim(part));
        if (pos == std::string::npos) {
            break;
        }
        start = pos + 1;
    }
    return out;
}

} // namespace

CCGSLRconClient& CCGSLRconClient::instance()
{
    static CCGSLRconClient client;
    return client;
}

std::string CCGSLRconClient::sendSync(const std::string& host, int port, const std::string& password,
                                      const std::string& command, std::string* error)
{
    if (!ensureWsa()) {
        *error = "WSA 初始化失败";
        return std::string();
    }
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        *error = "RCON socket 创建失败";
        return std::string();
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(port));
    inet_pton(AF_INET, host.c_str(), &addr.sin_addr);

    // connect with 5s timeout
    u_long nonBlocking = 1;
    ioctlsocket(s, FIONBIO, &nonBlocking);
    const int cr = connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    bool connected = cr == 0;
    if (cr != 0) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(s, &fds);
        timeval tv{ 5, 0 };
        if (select(0, nullptr, &fds, nullptr, &tv) == 1) {
            int err = 0;
            int errLen = sizeof(err);
            getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &errLen);
            connected = err == 0;
        }
    }
    nonBlocking = 0;
    ioctlsocket(s, FIONBIO, &nonBlocking);
    if (!connected) {
        *error = "连接超时(" + host + ":" + std::to_string(port) + ")，RCON 端口可能尚未就绪";
        closesocket(s);
        return std::string();
    }

    int32_t id = 0;
    int32_t type = 0;
    std::string body;
    if (!sendPacket(s, 1, 3, password, error)) {
        closesocket(s);
        return std::string();
    }
    // 认证响应:帕鲁等游戏回 type 0 的空 RESPONSE_VALUE(id=1),标准 Source
    // 回 type 2 AUTH_RESPONSE —— 两者都视为成功,只有 id=-1 才是密码错误。
    if (!recvPacket(s, &id, &type, &body, error)) {
        closesocket(s);
        return std::string();
    }
    if (id == -1) {
        *error = "RCON 认证失败：密码错误";
        closesocket(s);
        return std::string();
    }
    if (!sendPacket(s, 2, 2, command, error)) {
        closesocket(s);
        return std::string();
    }
    // 指令响应:按 Source RCON 多包语义读取。帕鲁会在真正的响应前先回一个
    // 空 RESPONSE_VALUE(id=1 或 id=2 空体)——跳过空包/异 ID 包,直到收到
    // 与本指令 ID 匹配且非空的内容为止(最多 3 包,超时兜底)。
    std::string result;
    for (int guard = 0; guard < 3; ++guard) {
        std::string part;
        if (!recvPacket(s, &id, &type, &part, error, 10000)) {
            if (!result.empty()) {
                break; // 已取到内容,末尾超时视为正常结束
            }
            closesocket(s);
            return std::string();
        }
        if (type == 0 && id == 2) {
            result += part;
            if (!part.empty()) {
                break;
            }
        }
        // 其余包(空体/异 ID)丢弃,继续等待真正的内容包。
    }
    closesocket(s);
    return result;
}

void CCGSLRconClient::sendCommand(const std::string& host, int port, const std::string& password,
                                  const std::string& command)
{
    runDetached([this, host, port, password, command]() {
        for (int attempt = 0; attempt < 30; ++attempt) {
            std::string error;
            const std::string body = sendSync(host, port, password, command, &error);
            if (!error.empty()
                && (startsWith(error, "连接超时") || startsWith(error, "连接失败"))) {
                std::this_thread::sleep_for(std::chrono::seconds(1));
                continue;
            }
            if (!error.empty()) {
                if (m_errorCb) {
                    m_errorCb(command, error);
                }
            } else if (m_resultCb) {
                m_resultCb(command, body);
            }
            return;
        }
        if (m_errorCb) {
            m_errorCb(command, "RCON 端口长时间未就绪");
        }
    });
}

std::string CCGSLRconClient::normalizeRconCommand(const std::string& command)
{
    const std::string cmd = trim(command);
    if (cmd.empty()) {
        return cmd;
    }
    const size_t sp = cmd.find(' ');
    const std::string head = sp == std::string::npos ? cmd : cmd.substr(0, sp);
    const std::string rest = sp == std::string::npos ? std::string() : cmd.substr(sp);
    if (head != toLower(head)) {
        return cmd; // contains uppercase: treat as already correct
    }
    static const std::map<std::string, std::string> aliases = {
        {"info", "Info"}, {"save", "Save"}, {"shutdown", "Shutdown"},
        {"doexit", "DoExit"}, {"broadcast", "Broadcast"}, {"showplayers", "ShowPlayers"},
        {"kickplayer", "KickPlayer"}, {"banplayer", "BanPlayer"}, {"unbanplayer", "UnBanPlayer"},
        {"teleporttoplayer", "TeleportToPlayer"}, {"teleporttome", "TeleportToMe"},
        {"adminpassword", "AdminPassword"}, {"banlist", "BanList"},
    };
    const auto it = aliases.find(toLower(head));
    std::string normalized = it != aliases.end() ? it->second : head;
    if (!normalized.empty()) {
        normalized[0] = static_cast<char>(::toupper(static_cast<unsigned char>(normalized[0])));
    }
    return normalized + rest;
}

namespace {
// Palworld 配置 key=value 解析(parsePalworldRcon / ensurePalworldRcon 共用):
// 返回 {key: value} 映射,值去引号与首尾空白。
std::map<std::string, std::string> parsePalworldIniSettings(const std::string& iniText)
{
    static const std::regex kvRe("([A-Za-z0-9_]+)\s*=\s*(\"[^\"]*\"|[^,)]*)");
    std::map<std::string, std::string> settings;
    for (std::sregex_iterator it(iniText.begin(), iniText.end(), kvRe), end; it != end; ++it) {
        std::string v = trim(it->str(2));
        if (!v.empty() && v.front() == '"' && v.back() == '"') {
            v = v.substr(1, v.size() - 2);
        }
        settings[it->str(1)] = v;
    }
    return settings;
}
} // namespace


std::vector<std::string> CCGSLRconClient::parsePalworldRcon(const std::string& iniText, const std::string& host,
                                                            int defaultPort)
{
    if (iniText.empty()) {
        return {};
    }
    const auto settings = parsePalworldIniSettings(iniText);
    if (toLower(settings.count("RCONEnabled") ? settings.at("RCONEnabled") : "") != "true") {
        return {};
    }
    const std::string password = settings.count("AdminPassword") ? settings.at("AdminPassword") : "";
    if (password.empty()) {
        return {};
    }
    int port = defaultPort;
    try {
        const int p = std::stoi(settings.count("RCONPort") ? settings.at("RCONPort") : "");
        if (p > 0) {
            port = p;
        }
    } catch (...) {
    }
    return {host, std::to_string(port), password};
}

std::vector<std::string> CCGSLRconClient::ensurePalworldRcon(const std::string& workingDir,
                                                             const std::string& configFile,
                                                             const std::string& host, int defaultPort)
{
    const std::string path = workingDir + "/" + configFile;
    std::string existing = readFile(path);

    static const std::string kSectionHeader = "[/Script/Pal.PalGameWorldSettings]";
    auto resolved = parsePalworldRcon(existing, host, defaultPort);
    if (!resolved.empty() && existing.find(kSectionHeader) != std::string::npos) {
        return resolved;
    }

    const auto settings = parsePalworldIniSettings(existing);

    std::string password = settings.count("AdminPassword") ? settings.at("AdminPassword") : "";
    if (password.empty()) {
        password = "ccgsl-" + std::to_string(GetTickCount64());
    }
    int port = defaultPort;
    try {
        const int p = std::stoi(settings.count("RCONPort") ? settings.at("RCONPort") : "");
        if (p > 0) {
            port = p;
        }
    } catch (...) {
    }

    const std::string newEntry = "RCONEnabled=True,RCONPort=" + std::to_string(port)
                                 + ",AdminPassword=\"" + password + "\"";

    std::string updated;
    static const std::regex optRe("OptionSettings\\s*=\\s*\\((.*?)\\)");
    std::smatch m;
    if (std::regex_search(existing, m, optRe)) {
        std::string inner = m[1].str();
        for (const std::string& key : {"RCONEnabled", "RCONPort", "AdminPassword"}) {
            const std::regex keyRe("\\b" + key + "\\s*=\\s*(\"[^\"]*\"|[^,)]*)");
            inner = std::regex_replace(inner, keyRe, "");
        }
        inner = trim(inner);
        while (!inner.empty() && inner.front() == ',') {
            inner.erase(0, 1);
        }
        const std::string newInner = inner.empty() ? newEntry : inner + "," + newEntry;
        updated = existing.substr(0, m.position()) + "OptionSettings=(" + newInner + ")"
                  + existing.substr(m.position() + m.length());
    } else {
        updated = trim(existing);
        if (!updated.empty()) {
            updated += "\n";
        }
        updated += kSectionHeader + "\nOptionSettings=(" + newEntry + ")\n";
    }
    if (updated.find(kSectionHeader) == std::string::npos) {
        updated = kSectionHeader + "\n" + trim(updated);
    }

    if (!writeFile(path, updated)) {
        return {};
    }
    return {host, std::to_string(port), password};
}

} // namespace ccgsl
