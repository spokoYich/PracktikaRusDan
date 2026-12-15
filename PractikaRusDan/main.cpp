#include <iostream>
#include <string>
#include <vector>
#include <unordered_map>
#include <thread>
#include <mutex>
#include <chrono>
#include <atomic>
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
// 1. Протокол ITTOP (из Шага 1)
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
// 2. RAII-обёртки для Winsock2 и UDP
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
// 4. Запуск UDP-радара
// ==========================================

int main() {
    SetConsoleCP(1251);
    SetConsoleOutputCP(1251);

    try {
        WinSockContext winSock;

        const std::string broadcastIp = "255.255.255.255";
        const uint16_t udpPort = 49500;

        std::string myId, myNick;
        std::cout << "Введите SENDER_ID (например, 1205): ";
        std::getline(std::cin, myId);
        std::cout << "Введите NICKNAME (без '|'): ";
        std::getline(std::cin, myNick);
        myNick.erase(std::remove(myNick.begin(), myNick.end(), '|'), myNick.end());

        PeerManager peerManager;
        UdpSocket udpSock;
        udpSock.bindPort(udpPort);

        std::atomic<bool> running{ true };

        // Поток 1: рассылка HELLO раз в 3 секунды
        std::thread broadcasterThread([&]() {
            std::string helloPkt = buildPacket("HELLO", myId, myNick);
            while (running) {
                udpSock.sendTo(helloPkt, broadcastIp, udpPort);
                for (int i = 0; i < 30 && running; ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
            }
            });

        // Поток 2: приём входящих UDP-пакетов
        std::thread udpListenerThread([&]() {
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

        // Поток 3: удаление тех, кто молчит > 10 секунд
        std::thread cleanerThread([&]() {
            while (running) {
                std::this_thread::sleep_for(std::chrono::seconds(1));
                peerManager.removeInactive(std::chrono::seconds(10));
            }
            });

        safePrint("UDP-радар запущен! Команды: /list, /exit");

        std::string cmd;
        while (running && std::getline(std::cin, cmd)) {
            if (cmd == "/exit") {
                udpSock.sendTo(buildPacket("BYE", myId, myNick), broadcastIp, udpPort);
                running = false;
                break;
            }
            else if (cmd == "/list") {
                peerManager.printPeers();
            }
        }

        udpSock.closeSocket();

        if (broadcasterThread.joinable()) broadcasterThread.join();
        if (udpListenerThread.joinable()) udpListenerThread.join();
        if (cleanerThread.joinable()) cleanerThread.join();

        safePrint("Выход выполнен без зависаний.");
    }
    catch (const std::exception& ex) {
        std::cerr << "Ошибка: " << ex.what() << std::endl;
        return 1;
    }

    return 0;
}
