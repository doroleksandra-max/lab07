# EventHub — служба подій та підписок (ЛР №7, варіант 1)

Команда ПЗ-22: Дорож О. І., Карпуха С., Ільків С.  
ОС: Windows 11 Pro x64, компілятор MSVC 19.51 (Visual Studio 2026), C++17.

## Процеси

| Процес | Файл | Роль |
|---|---|---|
| Broker | `server.exe` | TCP-сервер 127.0.0.1, потік на кожного клієнта, стан підписок і лічильники |
| Клієнти A, B, C | `client.exe --id X` | видавці й підписувачі; окремий потік читає RES і EVT |
| Archive | `archive.exe` | дочірній процес сервера, записує прийняті події в `events.csv` і підтверджує ACK |

IPC: **TCP loopback** (клієнти ↔ сервер) і **два анонімні канали** (сервер ↔ Archive, stdin/stdout помічника).

## Збирання і запуск

```
build.bat
server.exe --port 50707
client.exe --port 50707 --id A      (так само B і C, в окремих консолях)
client.exe --port 50707 --bench N --pid <PID сервера>   (тест T7)
run_t7.ps1                           (T7 для N = 1, 5, 10)
```

Або у Visual Studio: відкрити `EventHub.sln` (проєкти server, client, archive), конфігурація Release|x64, Build Solution.
Усі три exe збираються в цей самий каталог. Аргументи для запуску з налагоджувачем уже задані в проєктах
(server: `--port 50707`, client: `--port 50707 --id A`).

Сервер запускає `archive.exe` з того самого каталогу. Файли `journal.csv` і `events.csv` створюються в поточному каталозі сервера.
Завершення сервера — Ctrl+C: закривається канал команд, Archive отримує EOF і виходить, сервер забирає його код завершення.

## Протокол клієнт ↔ сервер (TCP)

ASCII-рядки, поля через `;`, кінець рядка LF. Поля не містять `;`, CR, LF.

```
REQ;<request_id>;<client_id>;<OP>;<arg1>;...
RES;<request_id>;OK;<data1>;...
RES;<request_id>;ERR;<error_code>
EVT;EVENT;<event_id>;<topic>;<value>
```

- `request_id` — додатне ціле, у межах з’єднання кожен наступний більший за попередній.
- Запит — до 512 байтів з LF, відповідь/подія — до 4096 байтів. Довший запит: `ERR;BAD_REQUEST` і від’єднання.
- Один незавершений REQ на з’єднання; клієнт чекає відповідь не довше 10 с.
- EVT може прийти між будь-якими відповідями.

| Операція | Відповідь OK | Помилки |
|---|---|---|
| `HELLO` (client_id = A, B, C, L1…L10) | `HELLO;<id>` | BAD_REQUEST, DUPLICATE (ID уже підключено), BAD_STATE (повторний HELLO) |
| `PROBE;token` | `PROBE;token` (через Archive) | BAD_REQUEST, HELPER_ERROR |
| `SUB;topic` / `UNSUB;topic` (TEMP, BUILD) | `SUB;topic` / `UNSUB;topic` | BAD_REQUEST, NOT_FOUND (UNSUB без підписки) |
| `PUB;event_id;topic;value` | `PUB;event_id;delivered=N` | BAD_REQUEST, DUPLICATE, HELPER_ERROR |
| `STATS` | `STATS;BUILD=n,TEMP=n;<id>:<topic>,...` (або `-`) | BAD_REQUEST |
| `QUIT` | `BYE`, сервер закриває з’єднання | — |
| інша | — | UNKNOWN_OP |

Будь-яка операція, крім HELLO і QUIT, до HELLO → `BAD_STATE`; client_id у запиті не збігається з прив’язаним → `BAD_REQUEST`.

## Протокол сервер ↔ Archive (анонімні канали)

```
PROBE;<token>                          -> ACK;<token>
SAVE;<event_id>;<topic>;<value>;<pub>  -> ACK;<event_id>   (рядок уже записано в events.csv)
```

До Archive одночасно йде лише один запит (mutex на сервері), відповідь чекається не довше 10 с.
EOF/помилка каналу або тайм-аут → `HELPER_ERROR`, сервер продовжує обслуговувати безпечні операції (SUB, STATS, QUIT).

## Правила стану

- Подія вважається прийнятою лише після ACK від Archive; тоді збільшується лічильник теми і розсилаються EVT поточним підписувачам.
- event_id займається під mutex до звернення до Archive, тому два однакові PUB одночасно не пройдуть; при помилці Archive ID звільняється.
- Підписки належать з’єднанню: діють до UNSUB або від’єднання. Від’єднаним клієнтам події не зберігаються.
- Повільний одержувач: SO_SNDTIMEO = 2 с; якщо запис не вдався, клієнта від’єднуємо із записом у журнал.

## Журнал

`journal.csv` (спільний для всіх процесів, дозапис FILE_APPEND_DATA):
`час;PID;роль;client_id;request_id або event_id;операція;результат`
