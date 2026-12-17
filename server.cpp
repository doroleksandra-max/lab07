// EventHub Broker: TCP-сервер на 127.0.0.1, потік на кожного клієнта.
// Помічник Archive - дочірній процес, зв'язок через два анонімні канали.
// Запуск: server.exe --port 50707
#include "common.h"
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

struct Client {
    SOCKET s;
    std::string id;               // A, B, C або L1..L10 після HELLO
    std::set<std::string> topics; // підписки (set - повторна підписка не дублюється)
    std::mutex wmx;               // один запис у сокет за раз
};

// ---- стан сервера (захищений stateMx) ----
std::mutex stateMx;
std::map<std::string, std::shared_ptr<Client>> clients;
std::set<std::string> eventIds;                          // прийняті event_id
std::map<std::string, int> accepted = {{"BUILD", 0}, {"TEMP", 0}};

// ---- помічник ----
HANDLE toHelper = NULL, fromHelper = NULL;
PROCESS_INFORMATION helperPi{};
std::mutex helperMx;                 // до помічника одночасно йде лише один запит
std::mutex rmx;
std::condition_variable rcv;
std::deque<std::string> replies;     // рядки, прочитані з каналу помічника
bool helperDead = false;
SOCKET listenSock = INVALID_SOCKET;

bool start_helper() {
    // два канали: сервер -> помічник (його stdin) і помічник -> сервер (його stdout)
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE childIn = NULL, childOut = NULL;
    if (!CreatePipe(&childIn, &toHelper, &sa, 0) || !CreatePipe(&fromHelper, &childOut, &sa, 0)) {
        printf("CreatePipe error %lu\n", GetLastError());
        return false;
    }
    // кінці сервера не повинні успадковуватися, інакше помічник не побачить EOF
    SetHandleInformation(toHelper, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(fromHelper, HANDLE_FLAG_INHERIT, 0);

    HANDLE errDup = NULL;
    DuplicateHandle(GetCurrentProcess(), GetStdHandle(STD_ERROR_HANDLE), GetCurrentProcess(), &errDup, 0, TRUE,
                    DUPLICATE_SAME_ACCESS);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = childIn;
    si.hStdOutput = childOut;
    si.hStdError = errDup;

    // archive.exe лежить поруч із server.exe
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(NULL, path, MAX_PATH);
    std::wstring cmd = path;
    cmd = L"\"" + cmd.substr(0, cmd.find_last_of(L'\\') + 1) + L"archive.exe\"";

    BOOL ok = CreateProcessW(NULL, &cmd[0], NULL, NULL, TRUE, 0, NULL, NULL, &si, &helperPi);
    DWORD err = GetLastError();
    // копії кінців, переданих дочірньому процесу, батькові вже не потрібні
    CloseHandle(childIn);
    CloseHandle(childOut);
    if (errDup) CloseHandle(errDup);
    if (!ok) {
        printf("CreateProcessW(archive.exe) error %lu\n", err);
        return false;
    }
    return true;
}

// окремий потік читає всі відповіді помічника
void helper_reader() {
    std::string buf;
    char tmp[1024];
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(fromHelper, tmp, sizeof(tmp), &got, NULL) || got == 0) break;
        buf.append(tmp, got);
        size_t p;
        while ((p = buf.find('\n')) != std::string::npos) {
            std::lock_guard<std::mutex> lk(rmx);
            replies.push_back(buf.substr(0, p));
            buf.erase(0, p + 1);
        }
        rcv.notify_all();
    }
    DWORD err = GetLastError();
    {
        std::lock_guard<std::mutex> lk(rmx);
        helperDead = true;
    }
    rcv.notify_all();
    journal("server", "-", "-", "HELPER", err == ERROR_BROKEN_PIPE ? "EOF" : "ERROR " + std::to_string(err));
}

// надіслати команду помічнику і дочекатися відповіді (не більше 10 с); "" - помилка або тайм-аут
std::string helper_call(const std::string& cmd) {
    std::lock_guard<std::mutex> one(helperMx);
    {
        std::lock_guard<std::mutex> lk(rmx);
        if (helperDead) return "";
        replies.clear();
    }
    std::string msg = cmd + "\n";
    DWORD w = 0;
    if (!WriteFile(toHelper, msg.data(), (DWORD)msg.size(), &w, NULL) || w != msg.size()) return "";

    std::unique_lock<std::mutex> lk(rmx);
    if (!rcv.wait_for(lk, std::chrono::seconds(10), [] { return !replies.empty() || helperDead; })) return "";
    if (replies.empty()) return "";
    std::string r = replies.front();
    replies.pop_front();
    return r;
}

// запис у сокет клієнта; якщо клієнт не читає (SO_SNDTIMEO) або з'єднання розірване - від'єднуємо
void send_to(const std::shared_ptr<Client>& c, const std::string& line) {
    std::lock_guard<std::mutex> lk(c->wmx);
    if (!send_all(c->s, line + "\n")) {
        journal("server", c->id, "-", "SEND", "FAILED " + std::to_string(WSAGetLastError()) + ", disconnect");
        shutdown(c->s, SD_BOTH);
    }
}

bool valid_client_id(const std::string& id) {
    if (id == "A" || id == "B" || id == "C") return true;
    for (int i = 1; i <= 10; i++)
        if (id == "L" + std::to_string(i)) return true;
    return false;
}

bool valid_topic(const std::string& t) { return t == "TEMP" || t == "BUILD"; }

// обробка одного запиту REQ;id;client;OP;args -> рядок відповіді
std::string handle(const std::shared_ptr<Client>& c, const std::vector<std::string>& f, const std::string& rid,
                   bool& quit) {
    const std::string& op = f[3];
    std::string ok = "RES;" + rid + ";OK;";
    std::string err = "RES;" + rid + ";ERR;";

    if (op == "HELLO") {
        if (f.size() != 4 || !valid_client_id(f[2])) return err + "BAD_REQUEST";
        if (!c->id.empty()) return err + "BAD_STATE";
        std::lock_guard<std::mutex> lk(stateMx);
        if (clients.count(f[2])) return err + "DUPLICATE";
        c->id = f[2];
        clients[c->id] = c;
        return ok + "HELLO;" + c->id;
    }
    if (op == "QUIT") {
        if (f.size() != 4) return err + "BAD_REQUEST";
        quit = true;
        return ok + "BYE";
    }
    if (c->id.empty()) return err + "BAD_STATE";      // спершу HELLO
    if (f[2] != c->id) return err + "BAD_REQUEST";

    if (op == "PROBE") {
        if (f.size() != 5 || f[4].empty()) return err + "BAD_REQUEST";
        std::string r = helper_call("PROBE;" + f[4]);
        if (r != "ACK;" + f[4]) return err + "HELPER_ERROR";
        return ok + "PROBE;" + f[4];
    }
    if (op == "SUB" || op == "UNSUB") {
        if (f.size() != 5 || !valid_topic(f[4])) return err + "BAD_REQUEST";
        std::lock_guard<std::mutex> lk(stateMx);
        if (op == "SUB") {
            c->topics.insert(f[4]);
        } else if (c->topics.erase(f[4]) == 0) {
            return err + "NOT_FOUND";
        }
        return ok + op + ";" + f[4];
    }
    if (op == "PUB") {
        if (f.size() != 7 || f[4].empty() || !valid_topic(f[5]) || f[6].empty()) return err + "BAD_REQUEST";
        const std::string &eid = f[4], &topic = f[5], &value = f[6];
        {
            // event_id займаємо одразу, щоб два однакові PUB не пройшли одночасно
            std::lock_guard<std::mutex> lk(stateMx);
            if (!eventIds.insert(eid).second) return err + "DUPLICATE";
        }
        // подія вважається прийнятою лише після ACK від Archive
        if (helper_call("SAVE;" + eid + ";" + topic + ";" + value + ";" + c->id) != "ACK;" + eid) {
            std::lock_guard<std::mutex> lk(stateMx);
            eventIds.erase(eid);
            return err + "HELPER_ERROR";
        }
        std::vector<std::shared_ptr<Client>> subs;
        {
            std::lock_guard<std::mutex> lk(stateMx);
            accepted[topic]++;
            for (auto& kv : clients)
                if (kv.second->topics.count(topic)) subs.push_back(kv.second);
        }
        // розсилка - вже без stateMx
        for (auto& s : subs) {
            send_to(s, "EVT;EVENT;" + eid + ";" + topic + ";" + value);
            journal("server", s->id, eid, "DELIVER", topic);
        }
        return ok + "PUB;" + eid + ";delivered=" + std::to_string(subs.size());
    }
    if (op == "STATS") {
        if (f.size() != 4) return err + "BAD_REQUEST";
        std::lock_guard<std::mutex> lk(stateMx);
        std::string counts, subs;
        for (auto& kv : accepted) counts += (counts.empty() ? "" : ",") + kv.first + "=" + std::to_string(kv.second);
        for (auto& kv : clients)
            for (auto& t : kv.second->topics) subs += (subs.empty() ? "" : ",") + kv.first + ":" + t;
        return ok + "STATS;" + counts + ";" + (subs.empty() ? "-" : subs);
    }
    return err + "UNKNOWN_OP";
}

void serve(SOCKET s) {
    auto c = std::make_shared<Client>();
    c->s = s;
    LineReader rd{s};
    long long lastId = 0;
    bool quit = false;
    while (!quit) {
        std::string line;
        int r = rd.next(line, MAX_REQ);
        if (r == -2) {
            send_to(c, "RES;0;ERR;BAD_REQUEST");
            journal("server", c->id, "-", "FRAME", "TOO_LONG, disconnect");
            break;
        }
        if (r <= 0) {
            journal("server", c->id, "-", "DISCONNECT",
                    r == 0 ? "EOF" : "ERROR " + std::to_string(WSAGetLastError()));
            break;
        }
        auto f = split(line);
        long long id = (f.size() >= 2) ? atoll(f[1].c_str()) : 0;
        // request_id - додатне ціле, що зростає в межах з'єднання
        if (f.size() < 4 || f[0] != "REQ" || id <= lastId || std::to_string(id) != f[1]) {
            send_to(c, "RES;" + std::string(id > 0 ? f[1] : "0") + ";ERR;BAD_REQUEST");
            journal("server", c->id, f.size() >= 2 ? f[1] : "-", "?", "BAD_REQUEST");
            continue;
        }
        lastId = id;
        std::string res = handle(c, f, f[1], quit);
        send_to(c, res);
        journal("server", c->id.empty() ? f[2] : c->id, f[1], f[3], res.substr(res.find(";", 4) + 1));
    }
    {
        // звільнити ресурси клієнта: ID і підписки
        std::lock_guard<std::mutex> lk(stateMx);
        auto it = clients.find(c->id);
        if (it != clients.end() && it->second == c) clients.erase(it);
    }
    closesocket(s);
}

BOOL WINAPI on_ctrl(DWORD) {
    // Ctrl+C: закрити слухаючий сокет, accept у main поверне помилку
    closesocket(listenSock);
    return TRUE;
}

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    int port = arg_int(argc, argv, "--port", 50707);
    if (!init_winsock()) return 1;

    listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in addr = loopback(port);
    if (listenSock == INVALID_SOCKET || bind(listenSock, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR ||
        listen(listenSock, SOMAXCONN) == SOCKET_ERROR) {
        printf("socket/bind/listen error %d\n", WSAGetLastError());
        return 1;
    }
    // сокет не повинен успадковуватися помічником
    SetHandleInformation((HANDLE)listenSock, HANDLE_FLAG_INHERIT, 0);
    if (!start_helper()) return 1;
    std::thread(helper_reader).detach();
    SetConsoleCtrlHandler(on_ctrl, TRUE);
    printf("EventHub server PID %lu, archive PID %lu, listening 127.0.0.1:%d\n", GetCurrentProcessId(),
           helperPi.dwProcessId, port);
    fflush(stdout);
    journal("server", "-", "-", "START", "archive_pid=" + std::to_string(helperPi.dwProcessId));

    for (;;) {
        SOCKET cs = accept(listenSock, NULL, NULL);
        if (cs == INVALID_SOCKET) break;
        DWORD tmo = 2000;  // повільний одержувач: не чекати на send довше 2 с
        setsockopt(cs, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tmo, sizeof(tmo));
        std::thread(serve, cs).detach();
    }

    // завершення: закрити канал команд -> Archive отримає EOF і вийде сам
    journal("server", "-", "-", "STOP", "closing archive pipe");
    CloseHandle(toHelper);
    DWORD code = 0;
    if (WaitForSingleObject(helperPi.hProcess, 5000) == WAIT_OBJECT_0) GetExitCodeProcess(helperPi.hProcess, &code);
    journal("server", "-", "-", "STOP", "archive exit code " + std::to_string(code));
    CloseHandle(helperPi.hProcess);
    CloseHandle(helperPi.hThread);
    WSACleanup();
    return 0;
}
