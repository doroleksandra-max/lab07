# Експеримент T7: для N = 1, 5, 10 запускається новий сервер (з Archive), потім тестовий клієнт
# відкриває N з'єднань L1..LN, кожне надсилає 50 PROBE. Результати дописуються в t7\results_t7.csv.
$ErrorActionPreference = 'Stop'
$dir = Join-Path $PSScriptRoot 't7'
New-Item -ItemType Directory -Force $dir | Out-Null
Set-Location $dir
Remove-Item results_t7.csv, journal.csv, events.csv -ErrorAction SilentlyContinue
'N;S;E;T_s;RTT_ms;S_per_T;CPU_ms;RAM_KB' | Out-File -Encoding ascii results_t7.csv

foreach ($n in 1, 5, 10) {
    # однаковий стан перед кожним виміром - щойно запущений сервер
    $srv = Start-Process ..\server.exe -ArgumentList '--port 50707' -WorkingDirectory $dir -WindowStyle Hidden -PassThru
    while (-not (Get-NetTCPConnection -LocalPort 50707 -State Listen -ErrorAction SilentlyContinue)) { Start-Sleep -Milliseconds 100 }
    ..\client.exe --port 50707 --bench $n --count 50 --pid $srv.Id
    Stop-Process -Id $srv.Id
    $srv.WaitForExit()
    while (Get-Process archive -ErrorAction SilentlyContinue) { Start-Sleep -Milliseconds 100 }
}
Get-Content results_t7.csv
