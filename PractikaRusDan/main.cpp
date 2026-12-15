#include <iostream>
#include <string>
#include <vector>
#include <Windows.h>

struct Packet {
    std::string type;
    std::string senderId;
    std::string nickname;
    std::string payload;
};

std::string buildPacket(const std::string& type, const std::string& senderId,
    const std::string& nickname, const std::string& payload = "", bool addNewline = false) {
    std::string pkt = "ITTOP|1|" + type + "|" + senderId + "|" + nickname + "|" + payload;
    if (addNewline) {
        pkt += "\n";
    }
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

int main() {
    system("chcp 1251");
    std::string hello = buildPacket("HELLO", "1205", "Ivan");
    Packet p1;
    std::cout << "“ÂÒÚ 1 (HELLO): " << (parsePacket(hello, p1) ? "Œ  -> " + p1.nickname : "Œÿ»¡ ¿") << "\n";

    std::string msg = "ITTOP|1|MSG|1205|Ivan|œË‚ÂÚ, Í‡Í ‰ÂÎ‡?";
    Packet p2;
    std::cout << "“ÂÒÚ 2 (MSG):   " << (parsePacket(msg, p2) ? "Œ  -> " + p2.payload : "Œÿ»¡ ¿") << "\n";

    std::string bad = "ITTOP|1|HELLO|1205|Ivan";
    Packet p3;
    std::cout << "“ÂÒÚ 3 (¡ËÚ˚È): " << (!parsePacket(bad, p3) ? "Œ  (ÓÚ·Ó¯ÂÌ)" : "Œÿ»¡ ¿ (ÔÓÔÛ˘ÂÌ)") << "\n";

    return 0;
}
