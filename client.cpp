// EventHub клієнт.
//   client.exe --port 50707 --id A                - інтерактивний сеанс (команди з клавіатури: SUB TEMP, PUB E1 TEMP 21 ...)
//   client.exe --port 50707 --bench N --pid PID   - тест T7: N з'єднань L1..LN, кожне по 50 PROBE
#include "common.h"
#include <psapi.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>
#pragma comment(lib, "Psapi.lib")

using Clock = std::chrono::steady_clock;  // монотонний годинник

SOCKET connect_server(int port) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return s;
    sockaddr_in a = loopback(port);
    if (connect(s, (sockaddr*)&a, sizeof(a)) == SOCKET_ERROR) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

// ------------------------- інтерактивний клієнт -------------------------
std::mutex mx;
std::condition_variable cv;
std::string lastRes;     // остання відповідь RES
bool closed = false;     // сервер закрив з'єднання
std::string myId;

// окремий потік читає все, що приходить від сервера: і RES, і EVT (події приходять без запиту)
void reader(SOCKET s) {
    LineReader rd{s};
    std::string line;
    int r;
    while ((r = rd.next(line, MAX_RES)) == 1) {
        auto f = split(line);
        if (f[0] == "EVT") {
            printf("  << %s\n", line.c_str());
            journal("client", myId, f.size() > 2 ? f[2] : "-", "EVT", line.substr(4), false);
        } else {
            printf("  <  %s\n", line.c_str());
            std::lock_guard<std::mutex> lk(mx);
            lastRes = line;
        }
        fflush(stdout);
        cv.notify_all();
    }
    printf("  !! з'єднання закрито сервером (%s)\n", r == 0 ? "EOF" : "помилка");
    fflush(stdout);
    std::lock_guard<std::mutex> lk(mx);
    closed = true;
    cv.notify_all();
}

// надіслати запит і дочекатися відповіді з тим самим request_id (не більше 10 с)
bool request(SOCKET s, int id, const std::string& body) {
    std::string msg = "REQ;" + std::to_string(id) + ";" + myId + ";" + body;
    std::unique_lock<std::mutex> lk(mx);
    lastRes.clear();
    printf("  >  %s\n", msg.c_str());
    fflush(stdout);
    if (!send_all(s, msg + "\n")) {
        printf("  !! send error %d\n", WSAGetLastError());
        return false;
    }
    std::string prefix = "RES;" + std::to_string(id) + ";";
    bool got = cv.wait_for(lk, std::chrono::seconds(10),
                           [&] { return lastRes.rfind(prefix, 0) == 0 || closed; });
    if (!got || lastRes.rfind(prefix, 0) != 0) {
        // відповіді немає - не знаємо, чи виконано запит
        printf("  !! немає відповіді на запит %d: результат невідомий\n", id);
        fflush(stdout);
        return false;
    }
    journal("client", myId, std::to_string(id), split(body)[0], lastRes.substr(prefix.size()), false);
    return true;
}

int interactive(int port) {
    SOCKET s = connect_server(port);
    if (s == INVALID_SOCKET) {
        printf("connect error %d\n", WSAGetLastError());
        return 1;
    }
    printf("client %s PID %lu connected to 127.0.0.1:%d\n", myId.c_str(), GetCurrentProcessId(), port);
    std::thread rt(reader, s);
    int id = 1;
    request(s, id++, "HELLO");

    // команди вводяться через пробіл: SUB TEMP -> REQ;n;A;SUB;TEMP
    std::string line;
    while (!closed && std::getline(std::cin, line)) {
        std::istringstream ss(line);
        std::string w, body;
        while (ss >> w) body += (body.empty() ? "" : ";") + w;
        if (body.empty()) continue;
        request(s, id++, body);
        if (body == "QUIT") break;
    }
    if (!closed && std::cin.eof()) request(s, id++, "QUIT");  // кінець вводу = QUIT
    shutdown(s, SD_BOTH);
    rt.join();
    closesocket(s);
    return 0;
}

// ------------------------- тест навантаження T7 -------------------------
struct BenchConn {
    SOCKET s = INVALID_SOCKET;
    std::string id;
    int ok = 0, errors = 0;
    double rttSum = 0;
};

std::mutex bmx;
std::condition_variable bcv;
int ready = 0;
bool go = false;

void bench_thread(BenchConn* c, int port, int idx, int count) {
    std::string id = "L" + std::to_string(idx);
    c->id = id;
    c->s = connect_server(port);
    bool okHello = false;
    LineReader rd{c->s};
    if (c->s != INVALID_SOCKET) {
        DWORD tmo = 10000;  // на одну відповідь чекаємо не більше 10 с
        setsockopt(c->s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tmo, sizeof(tmo));
        std::string line;
        okHello = send_all(c->s, "REQ;1;" + id + ";HELLO\n") && rd.next(line, MAX_RES) == 1 &&
                  line == "RES;1;OK;HELLO;" + id;
    }
    {
        // чекаємо, поки підключаться всі N
        std::unique_lock<std::mutex> lk(bmx);
        ready++;
        bcv.notify_all();
        bcv.wait(lk, [] { return go; });
    }
    for (int k = 1; k <= count; k++) {
        if (!okHello) {
            c->errors++;
            continue;
        }
        std::string rid = std::to_string(k + 1), token = id + "-" + std::to_string(k), line;
        auto t0 = Clock::now();
        bool ok = send_all(c->s, "REQ;" + rid + ";" + id + ";PROBE;" + token + "\n") &&
                  rd.next(line, MAX_RES) == 1 && line == "RES;" + rid + ";OK;PROBE;" + token;
        auto t1 = Clock::now();
        if (ok) {
            c->ok++;
            c->rttSum += std::chrono::duration<double, std::milli>(t1 - t0).count();
        } else {
            c->errors++;
            okHello = false;  // з'єднання розсинхронізоване, решту рахуємо помилками
        }
    }
}

double cpu_ms(HANDLE h) {
    FILETIME cr, ex, k, u;
    GetProcessTimes(h, &cr, &ex, &k, &u);
    ULARGE_INTEGER a, b;
    a.LowPart = k.dwLowDateTime;
    a.HighPart = k.dwHighDateTime;
    b.LowPart = u.dwLowDateTime;
    b.HighPart = u.dwHighDateTime;
    return (a.QuadPart + b.QuadPart) / 10000.0;  // одиниці по 100 нс -> мс
}

int bench(int port, int n, int count, DWORD serverPid) {
    HANDLE hs = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, serverPid);
    if (!hs) {
        printf("OpenProcess(%lu) error %lu\n", serverPid, GetLastError());
        return 1;
    }
    std::vector<BenchConn> conns(n);
    std::vector<std::thread> th;
    for (int i = 0; i < n; i++) th.emplace_back(bench_thread, &conns[i], port, i + 1, count);
    {
        std::unique_lock<std::mutex> lk(bmx);
        bcv.wait(lk, [&] { return ready == n; });
    }
    // відлік часу і CPU сервера - після підключення всіх клієнтів
    double cpu0 = cpu_ms(hs);
    auto t0 = Clock::now();
    {
        std::lock_guard<std::mutex> lk(bmx);
        go = true;
    }
    bcv.notify_all();
    for (auto& t : th) t.join();
    double T = std::chrono::duration<double>(Clock::now() - t0).count();
    double cpu1 = cpu_ms(hs);
    PROCESS_MEMORY_COUNTERS pmc{};
    GetProcessMemoryInfo(hs, &pmc, sizeof(pmc));  // Working Set - до відключення клієнтів
    CloseHandle(hs);

    int S = 0, E = 0;
    double sum = 0;
    for (auto& c : conns) {
        S += c.ok;
        E += c.errors;
        sum += c.rttSum;
        if (c.s != INVALID_SOCKET) {
            send_all(c.s, "REQ;" + std::to_string(count + 2) + ";" + c.id + ";QUIT\n");
            closesocket(c.s);
        }
    }
    double rtt = S ? sum / S : 0;
    printf("N=%d  S/E=%d/%d  T=%.3f s  RTT=%.3f ms  S/T=%.1f req/s  CPU=%.1f ms  RAM=%zu KB\n", n, S, E, T, rtt,
           S / T, cpu1 - cpu0, pmc.WorkingSetSize / 1024);

    FILE* f = nullptr;
    if (fopen_s(&f, "results_t7.csv", "a") == 0 && f) {
        fprintf(f, "%d;%d;%d;%.3f;%.3f;%.1f;%.1f;%zu\n", n, S, E, T, rtt, S / T, cpu1 - cpu0,
                pmc.WorkingSetSize / 1024);
        fclose(f);
    }
    return 0;
}

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    int port = arg_int(argc, argv, "--port", 50707);
    int n = arg_int(argc, argv, "--bench", 0);
    myId = arg_str(argc, argv, "--id", "");
    if (!init_winsock()) return 1;
    int rc;
    if (n > 0) {
        rc = bench(port, n, arg_int(argc, argv, "--count", 50), (DWORD)arg_int(argc, argv, "--pid", 0));
    } else if (!myId.empty()) {
        rc = interactive(port);
    } else {
        printf("usage: client --port P --id A | client --port P --bench N --pid SERVER_PID\n");
        rc = 1;
    }
    WSACleanup();
    return rc;
}
