// Archive - допоміжний процес. Його запускає сервер; stdin і stdout - це два анонімні канали.
// Команди (по рядку, кінець - LF):  PROBE;token  ->  ACK;token
//                                   SAVE;id;topic;value;publisher  ->  ACK;id  (подія записана в events.csv)
#include "common.h"

static HANDLE in, out;

static bool write_line(const std::string& s) {
    std::string msg = s + "\n";
    DWORD w = 0;
    return WriteFile(out, msg.data(), (DWORD)msg.size(), &w, NULL) && w == msg.size();
}

int main() {
    in = GetStdHandle(STD_INPUT_HANDLE);
    out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD pid = GetCurrentProcessId();
    // консоль спільна з сервером: Ctrl+C ігноруємо, Archive завершується лише після EOF від сервера
    SetConsoleCtrlHandler(NULL, TRUE);
    fprintf(stderr, "[archive] PID %lu started\n", pid);

    HANDLE csv = CreateFileA("events.csv", FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, NULL);
    if (csv == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "[archive] events.csv error %lu\n", GetLastError());
        return 1;
    }
    LARGE_INTEGER size{};
    GetFileSizeEx(csv, &size);
    if (size.QuadPart == 0) {
        DWORD w;
        WriteFile(csv, "time;event_id;topic;value;publisher\n", 36, &w, NULL);
    }

    std::string buf;
    char tmp[1024];
    for (;;) {
        DWORD got = 0;
        // ReadFile повертає FALSE (ERROR_BROKEN_PIPE), коли сервер закрив свій кінець каналу
        if (!ReadFile(in, tmp, sizeof(tmp), &got, NULL) || got == 0) break;
        buf.append(tmp, got);

        size_t p;
        while ((p = buf.find('\n')) != std::string::npos) {
            std::string line = buf.substr(0, p);
            buf.erase(0, p + 1);
            auto f = split(line);
            bool ok;
            if (f[0] == "PROBE" && f.size() == 2) {
                ok = write_line("ACK;" + f[1]);
            } else if (f[0] == "SAVE" && f.size() == 5) {
                // спершу зберегти подію у файл, лише потім підтвердити
                std::string row = now_str() + ";" + f[1] + ";" + f[2] + ";" + f[3] + ";" + f[4] + "\n";
                DWORD w = 0;
                if (WriteFile(csv, row.data(), (DWORD)row.size(), &w, NULL) && w == row.size()) {
                    journal("archive", f[4], f[1], "SAVE", "OK", false);
                    ok = write_line("ACK;" + f[1]);
                } else {
                    ok = write_line("ERR;" + f[1]);
                }
            } else {
                ok = write_line("ERR;BAD_REQUEST");
            }
            if (!ok) {
                fprintf(stderr, "[archive] write to server failed %lu\n", GetLastError());
                CloseHandle(csv);
                return 2;
            }
        }
    }
    CloseHandle(csv);
    fprintf(stderr, "[archive] PID %lu: EOF from server, exit\n", pid);
    return 0;
}
