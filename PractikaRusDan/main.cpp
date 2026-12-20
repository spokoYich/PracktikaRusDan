#include <iostream>
#include <string>
#include <vector>
#include <unordered_map>
#include <thread>
#include <mutex>
#include <chrono>
#include <atomic>
#include <sstream>
#include <algorithm>
#include <stdexcept>

#include <WinSock2.h>
#include <WS2tcpip.h>

std::mutex g_coutMutex;

void safePrint(const std::string& msg) {
    std::lock_guard<std::mutex> lock(g_coutMutex);
    std::cout << msg << std::endl;
}

// ==========================================
// 1. Протокол ITTOP
// ==========================================

struct Packet {
    std::string type;
    std::string senderId;
    std::string nickname;
    std::string payload;
};

std::string buildPacket(const std::string& type, const std::string& senderId,
    const std::string& nickname, const std::string& payload = "", bool addNewline = false) {
    std::string pkt = "ITTOP|1|" + type + "|" + senderId + "|" + nickname + "|" + payload;
    if (addNewline) pkt += "\n";
    return pkt;
}

bool parsePacket(const std::string& raw, Packet& out) {
    std::vector<std::string> parts;
    size_t start = 0;
    size_t pos = 0;

    while ((pos = raw.find('|', start)) != std::string::npos) {
        parts.push_back(raw.substr(start, pos - start));
        start = pos + 1;
    }
    parts.push_back(raw.substr(start));

    if (parts.size() != 6) return false;
    if (parts[0] != "ITTOP" || parts[1] != "1") return false;
    if (parts[2].empty() || parts[3].empty() || parts[4].empty()) return false;

    out.type = parts[2];
    out.senderId = parts[3];
    out.nickname = parts[4];
    out.payload = parts[5];
    return true;
}

// ==========================================
// 2. RAII-обёртки для Winsock2 (UDP и TCP)
// ==========================================

class WinSockContext {
public:
    WinSockContext() {
        WSADATA wsData;
        if (WSAStartup(MAKEWORD(2, 2), &wsData) != 0) {
            throw std::runtime_error("Ошибка WSAStartup: " + std::to_string(WSAGetLastError()));
        }
    }
    ~WinSockContext() {
        WSACleanup();
    }
    WinSockContext(const WinSockContext&) = delete;
    WinSockContext& operator=(const WinSockContext&) = delete;
};

class UdpSocket {
private:
    SOCKET sock_ = INVALID_SOCKET;
public:
    UdpSocket() {
        sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock_ == INVALID_SOCKET) {
            throw std::runtime_error("Ошибка создания UDP-сокета");
        }
        BOOL opt = TRUE;
        setsockopt(sock_, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&opt), sizeof(opt));
        setsockopt(sock_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));
    }

    ~UdpSocket() {
        closeSocket();
    }

    UdpSocket(const UdpSocket&) = delete;
    UdpSocket& operator=(const UdpSocket&) = delete;

    void closeSocket() {
        if (sock_ != INVALID_SOCKET) {
            shutdown(sock_, SD_BOTH);
            closesocket(sock_);
            sock_ = INVALID_SOCKET;
        }
    }

    void bindPort(uint16_t port) {
        sockaddr_in addr;
        SecureZeroMemory(&addr, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(port);

        if (bind(sock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
            throw std::runtime_error("Ошибка bind UDP порта " + std::to_string(port));
        }
    }

    bool sendTo(const std::string& data, const std::string& ip, uint16_t port) {
        if (sock_ == INVALID_SOCKET) return false;
        sockaddr_in dest;
        SecureZeroMemory(&dest, sizeof(dest));
        dest.sin_family = AF_INET;
        dest.sin_port = htons(port);
        if (inet_pton(AF_INET, ip.c_str(), &dest.sin_addr) != 1) return false;

        int sent = sendto(sock_, data.c_str(), static_cast<int>(data.size()), 0,
            reinterpret_cast<sockaddr*>(&dest), sizeof(dest));
        return sent == static_cast<int>(data.size());
    }

    bool recvFrom(std::string& outData, std::string& outIp) {
        if (sock_ == INVALID_SOCKET) return false;
        char buf[2048];
        sockaddr_in sender;
        SecureZeroMemory(&sender, sizeof(sender));
        int senderLen = sizeof(sender);

        int bytes = recvfrom(sock_, buf, sizeof(buf) - 1, 0,
            reinterpret_cast<sockaddr*>(&sender), &senderLen);
        if (bytes <= 0) return false;

        buf[bytes] = '\0';
        outData.assign(buf, static_cast<size_t>(bytes));

        char ipStr[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &sender.sin_addr, ipStr, sizeof(ipStr));
        outIp = ipStr;
        return true;
    }
};

class TcpClient {
private:
    SOCKET sock_ = INVALID_SOCKET;
public:
    TcpClient() = default;
    explicit TcpClient(SOCKET existingSock) : sock_(existingSock) {}

    ~TcpClient() {
        closeSocket();
    }

    TcpClient(const TcpClient&) = delete;
    TcpClient& operator=(const TcpClient&) = delete;

    void closeSocket() {
        if (sock_ != INVALID_SOCKET) {
            shutdown(sock_, SD_BOTH);
            closesocket(sock_);
            sock_ = INVALID_SOCKET;
        }
    }

    bool connectTo(const std::string& ip, uint16_t port) {
        sock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sock_ == INVALID_SOCKET) return false;

        sockaddr_in addr;
        SecureZeroMemory(&addr, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        if (inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1) return false;

        return connect(sock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
    }

    bool sendAll(const std::string& data) {
        if (sock_ == INVALID_SOCKET) return false;
        size_t totalSent = 0;
        while (totalSent < data.size()) {
            int sent = send(sock_, data.c_str() + totalSent, static_cast<int>(data.size() - totalSent), 0);
            if (sent <= 0) return false;
            totalSent += static_cast<size_t>(sent);
        }
        return true;
    }

    bool recvLine(std::string& outLine, size_t maxLen = 4096) {
        if (sock_ == INVALID_SOCKET) return false;
        outLine.clear();
        char ch;
        while (outLine.size() < maxLen) {
            int res = recv(sock_, &ch, 1, 0);
            if (res <= 0) return false;
            if (ch == '\n') return true;
            if (ch != '\r') outLine.push_back(ch);
        }
        return false;
    }
};

class TcpServer {
private:
    SOCKET listenSock_ = INVALID_SOCKET;
public:
    TcpServer() {
        listenSock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listenSock_ == INVALID_SOCKET) {
            throw std::runtime_error("Ошибка создания TCP-сервера");
        }
        BOOL opt = TRUE;
        setsockopt(listenSock_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));
    }

    ~TcpServer() {
        closeSocket();
    }

    TcpServer(const TcpServer&) = delete;
    TcpServer& operator=(const TcpServer&) = delete;

    void closeSocket() {
        if (listenSock_ != INVALID_SOCKET) {
            shutdown(listenSock_, SD_BOTH);
            closesocket(listenSock_);
            listenSock_ = INVALID_SOCKET;
        }
    }

    void startListen(uint16_t port) {
        sockaddr_in addr;
        SecureZeroMemory(&addr, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(port);

        if (bind(listenSock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
            throw std::runtime_error("Ошибка bind TCP порта " + std::to_string(port));
        }
        if (listen(listenSock_, SOMAXCONN) == SOCKET_ERROR) {
            throw std::runtime_error("Ошибка listen TCP");
        }
    }

    SOCKET acceptClient() {
        if (listenSock_ == INVALID_SOCKET) return INVALID_SOCKET;
        sockaddr_in clientAddr;
        SecureZeroMemory(&clientAddr, sizeof(clientAddr));
        int len = sizeof(clientAddr);
        return accept(listenSock_, reinterpret_cast<sockaddr*>(&clientAddr), &len);
    }
};

// ==========================================
// 3. Потокобезопасная таблица пиров
// ==========================================

struct PeerInfo {
    std::string nickname;
    std::string ip;
    std::chrono::steady_clock::time_point lastSeen;
};

class PeerManager {
private:
    std::unordered_map<std::string, PeerInfo> peers_;
    mutable std::mutex mutex_;
public:
    void updatePeer(const std::string& id, const std::string& nick, const std::string& ip) {
        std::lock_guard<std::mutex> lock(mutex_);
        peers_[id] = PeerInfo{ nick, ip, std::chrono::steady_clock::now() };
    }

    void removePeer(const std::string& id) {
        std::lock_guard<std::mutex> lock(mutex_);
        peers_.erase(id);
    }

    void removeInactive(std::chrono::seconds timeout) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto now = std::chrono::steady_clock::now();
        for (auto it = peers_.begin(); it != peers_.end(); ) {
            if (now - it->second.lastSeen > timeout) {
                it = peers_.erase(it);
            }
            else {
                ++it;
            }
        }
    }

    bool getPeer(const std::string& id, PeerInfo& out) const {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = peers_.find(id);
        if (it == peers_.end()) return false;
        out = it->second;
        return true;
    }

    void printPeers() const {
        std::lock_guard<std::mutex> lock(mutex_);
        std::lock_guard<std::mutex> ioLock(g_coutMutex);
        std::cout << "\n--- Активные пользователи (" << peers_.size() << ") ---\n";
        for (const auto& pair : peers_) {
            std::cout << "ID: " << pair.first << " | Ник: " << pair.second.nickname
                << " | IP: " << pair.second.ip << "\n";
        }
        std::cout << "----------------------------------\n";
    }
};
// ==========================================
// 4. Главный поток и 4 фоновых потока
// ==========================================
int main(int argc, char* argv[]) {
    SetConsoleCP(1251);
    SetConsoleOutputCP(1251);
    try {
        WinSockContext winSock;
        std::string broadcastIp = "255.255.255.255";
        uint16_t udpPort = 49500;
        uint16_t tcpPort = 49500;
        if (argc >= 2) broadcastIp = argv[1];
        if (argc >= 3) tcpPort = static_cast<uint16_t>(std::stoi(argv[2]));
        std::string myId, myNick;
        std::cout << "Введите SENDER_ID (например, 1205): ";
        std::getline(std::cin, myId);
        std::cout << "Введите NICKNAME (без '|'): ";
        std::getline(std::cin, myNick);
        myNick.erase(std::remove(myNick.begin(), myNick.end(), '|'), myNick.end());
        PeerManager peerManager;
        UdpSocket udpSock;
        udpSock.bindPort(udpPort);
        TcpServer tcpServer;
        tcpServer.startListen(tcpPort);
        std::atomic running{ true };
        // Поток 1: UdpBroadcaster (каждые 3 секунды HELLO)
        std::thread broadcasterThread(& {
        std::string helloPkt = buildPacket("HELLO", myId, myNick);
        while (running) {
        udpSock.sendTo(helloPkt, broadcastIp, udpPort);
        for (int i = 0; i < 30 && running; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        }
            });
        // Поток 2: UdpListener (приём HELLO и BYE)
        std::thread udpListenerThread(& {
        std::string raw, senderIp;
        while (running) {
        if (!udpSock.recvFrom(raw, senderIp)) continue;
        Packet pkt;
        if (!parsePacket(raw, pkt)) continue;
        if (pkt.senderId == myId) continue;
        if (pkt.type == "HELLO") {
        peerManager.updatePeer(pkt.senderId, pkt.nickname, senderIp);
        }
         else if (pkt.type == "BYE") {
      peerManager.removePeer(pkt.senderId);
      safePrint("[ИНФО] Вышел из сети: " + pkt.nickname);
      }
      }
            });
        // Поток 3: TcpServer (приём личных сообщений)
        std::thread tcpServerThread(& {
        while (running) {
        SOCKET clientSock = tcpServer.acceptClient();
        if (clientSock == INVALID_SOCKET) continue;
        TcpClient client(clientSock);
        std::string line;
        if (client.recvLine(line)) {
        Packet pkt;
        // Условную точку останова (Conditional Breakpoint) ставить сюда:
        if (parsePacket(line, pkt) && pkt.type == "MSG") {
        safePrint("\n[Сообщение от " + pkt.nickname + " (" + pkt.senderId + ")]: " + pkt.payload);
        std::string ack = buildPacket("ACK", myId, myNick, "", true);
        client.sendAll(ack);
        }
        }
        }
            });
        // Поток 4: Cleaner (очистка неактивных пиров > 10 сек)
        std::thread cleanerThread(& {
        while (running) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        peerManager.removeInactive(std::chrono::seconds(10));
        }
            });
        safePrint("Мессенджер запущен! Команды:\n  /list — список онлайн\n  /msg  <текст> — отправить сообщение\n  /exit — выход");
        // Главный поток: чтение команд пользователя
        std::string cmdLine;
        while (running && std::getline(std::cin, cmdLine)) {
            if (cmdLine == "/exit") {
                udpSock.sendTo(buildPacket("BYE", myId, myNick), broadcastIp, udpPort);
                running = false;
                break;
            }
            else if (cmdLine == "/list") {
                peerManager.printPeers();
            }
            else if (cmdLine.rfind("/msg ", 0) == 0) {
                std::istringstream iss(cmdLine.substr(5));
                std::string targetId;
                iss >> targetId;
                std::string text;
                std::getline(iss, text);
                if (!text.empty() && text[0] == ' ') text.erase(0, 1);
                text.erase(std::remove(text.begin(), text.end(), '\n'), text.end());
                text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
                text.erase(std::remove(text.begin(), text.end(), '|'), text.end());
                PeerInfo target;
                if (!peerManager.getPeer(targetId, target)) {
                    safePrint("[ОШИБКА] Пользователь с ID " + targetId + " не найден.");
                    continue;
                }
                TcpClient sender;
                if (sender.connectTo(target.ip, 49500)) {
                    std::string msgPkt = buildPacket("MSG", myId, myNick, text, true);
                    sender.sendAll(msgPkt);
                    std::string ackLine;
                    Packet ackPkt;
                    if (sender.recvLine(ackLine) && parsePacket(ackLine, ackPkt) && ackPkt.type == "ACK") {
                        safePrint("[ДОСТАВЛЕНО] Получатель: " + target.nickname);
                    }
                    else {
                        safePrint("[ВНИМАНИЕ] Ответ ACK не получен.");
                    }
                }
                else {
                    safePrint("[ОШИБКА] Не удалось подключиться к " + target.ip);
                }
            }
        }
        // Разблокировка accept() и recvFrom() при выходе
        udpSock.closeSocket();
        tcpServer.closeSocket();
        if (broadcasterThread.joinable()) broadcasterThread.join();
        if (udpListenerThread.joinable()) udpListenerThread.join();
        if (tcpServerThread.joinable()) tcpServerThread.join();
        if (cleanerThread.joinable()) cleanerThread.join();
        safePrint("Работа завершена корректно.");
    }
    catch (const std::exception& ex) {
        std::cerr << "Критическая ошибка: " << ex.what() << std::endl;
        return 1;
    }
    return 0;
}