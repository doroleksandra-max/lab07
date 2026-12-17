#pragma once
// Спільні функції для server, client і archive: протокол, TCP, журнал
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#pragma comment(lib, "Ws2_32.lib")

const size_t MAX_REQ = 512;   // запит разом з LF
const size_t MAX_RES = 4096;  // відповідь або подія разом з LF

inline std::vector<std::string> split(const std::string& s, char sep = ';') {
    std::vector<std::string> out;
    size_t start = 0;
    for (;;) {
        size_t p = s.find(sep, start);
        out.push_back(s.substr(start, p - start));
        if (p == std::string::npos) break;
        start = p + 1;
    }
    return out;
}

// send може передати лише частину буфера, тому шлемо в циклі
inline bool send_all(SOCKET s, const std::string& msg) {
    const char* p = msg.data();
    int left = (int)msg.size();
    while (left > 0) {
        int n = send(s, p, left, 0);
        if (n == SOCKET_ERROR || n == 0) return false;
        p += n;
        left -= n;
    }
    return true;
}

// TCP - потік байтів: накопичуємо дані до LF і віддаємо по одному рядку
struct LineReader {
    SOCKET s;
    std::string buf;
    // 1 - є рядок, 0 - співрозмовник закрив з'єднання, -1 - помилка recv, -2 - задовгий рядок
    int next(std::string& line, size_t maxLen) {
        for (;;) {
            size_t p = buf.find('\n');
            if (p != std::string::npos) {
                if (p + 1 > maxLen) return -2;
                line = buf.substr(0, p);
                buf.erase(0, p + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                return 1;
            }
            if (buf.size() >= maxLen) return -2;
            char tmp[1024];
            int n = recv(s, tmp, sizeof(tmp), 0);
            if (n == 0) return 0;
            if (n == SOCKET_ERROR) return -1;
            buf.append(tmp, n);
        }
    }
};

inline std::string now_str() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    char b[32];
    snprintf(b, sizeof(b), "%02d:%02d:%02d.%03d", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    return b;
}

// Спільний journal.csv: усі процеси дописують у кінець файла (FILE_APPEND_DATA),
// кожен рядок - один WriteFile, тому рядки різних процесів не перемішуються
inline void journal(const char* role, const std::string& client, const std::string& id,
                    const std::string& op, const std::string& result, bool echo = true) {
    static HANDLE h = CreateFileA("journal.csv", FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                  OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    std::string res = result;
    for (char& ch : res)
        if (ch == ';') ch = ' ';
    std::string line = now_str() + ";" + std::to_string(GetCurrentProcessId()) + ";" + role + ";" +
                       (client.empty() ? "-" : client) + ";" + id + ";" + op + ";" + res + "\n";
    if (h != INVALID_HANDLE_VALUE) {
        DWORD w;
        WriteFile(h, line.data(), (DWORD)line.size(), &w, NULL);
    }
    if (echo) {
        printf("%s", line.c_str());
        fflush(stdout);
    }
}

inline bool init_winsock() {
    WSADATA wsa{};
    int rc = WSAStartup(MAKEWORD(2, 2), &wsa);
    if (rc != 0) {
        printf("WSAStartup error %d\n", rc);
        return false;
    }
    return true;
}

inline sockaddr_in loopback(int port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons((u_short)port);
    InetPtonA(AF_INET, "127.0.0.1", &a.sin_addr);
    return a;
}

inline int arg_int(int argc, char** argv, const char* name, int def) {
    for (int i = 1; i + 1 < argc; i++)
        if (strcmp(argv[i], name) == 0) return atoi(argv[i + 1]);
    return def;
}

inline std::string arg_str(int argc, char** argv, const char* name, const char* def) {
    for (int i = 1; i + 1 < argc; i++)
        if (strcmp(argv[i], name) == 0) return argv[i + 1];
    return def;
}
