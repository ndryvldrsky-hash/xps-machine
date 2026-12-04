# Вход по лицу на XPS — управление модулем входа AlenaFaceCP.dll (04.12.2026). Запускать от SYSTEM или администратора.
#   alena_face.ps1 установить     — папка %ProgramData%\AlenaFace (ACL: SYSTEM и Администраторы), DLL в System32, регистрация
#   alena_face.ps1 снять          — убрать регистрацию (модуль пропадает с экрана входа; файлы остаются)
#   alena_face.ps1 пароль <логин> <base64 UTF-8 пароля>  — DPAPI машины → users\<логин>.dat
#   alena_face.ps1 войти <логин>  — только если на экране вход/блокировка (правило хозяина: активный сеанс не перебивать);
#                                   чужой заблокированный сеанс отключается (остаётся в фоне), затем команда модулю
#   alena_face.ps1 состояние
param([string]$Команда = "состояние", [string]$Логин = "", [string]$Пароль64 = "")
$ErrorActionPreference = "Stop"
$Папка = Join-Path $env:ProgramData "AlenaFace"
$CLSID = "{6B3B6A42-6E2B-4C41-9A0F-41C3A1E5F0A1}"
$DLL = Join-Path $env:SystemRoot "System32\AlenaFaceCP.dll"
$Журнал = Join-Path $Папка "face.log"
function Пиши($s) { Add-Content -Path $Журнал -Value ("{0:yyyy-MM-dd HH:mm:ss} {1}" -f (Get-Date), $s) -Encoding UTF8; $s }

function Консоль {
    # сеанс на мониторе: WTSGetActiveConsoleSessionId; экран входа/блокировки = в нём работает LogonUI
    Add-Type -Namespace W -Name T -MemberDefinition '[DllImport("kernel32.dll")] public static extern uint WTSGetActiveConsoleSessionId();' -ErrorAction SilentlyContinue
    $id = [W.T]::WTSGetActiveConsoleSessionId()
    $logonui = @(Get-Process LogonUI -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq $id }).Count -gt 0
    $кто = ""
    $q = (query session $id 2>$null | Select-Object -Skip 1) -join " "
    if ($q -match "^\s*>?\s*(\S+)?\s+(\S+)\s+$id\s") { }
    $p = Get-CimInstance Win32_Process -Filter "Name='explorer.exe'" -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq $id } | Select-Object -First 1
    if ($p) { $o = Invoke-CimMethod -InputObject $p -MethodName GetOwner; $кто = "$($o.Domain)\$($o.User)" }
    [pscustomobject]@{ Сеанс = $id; ЭкранВхода = $logonui; Пользователь = $кто }
}

switch ($Команда) {
    "установить" {
        New-Item -ItemType Directory -Force (Join-Path $Папка "users") | Out-Null
        icacls $Папка /inheritance:r /grant:r "*S-1-5-18:(OI)(CI)F" "*S-1-5-32-544:(OI)(CI)F" | Out-Null
        Copy-Item (Join-Path $PSScriptRoot "AlenaFaceCP.dll") $DLL -Force
        New-Item -Force "HKLM:\SOFTWARE\Classes\CLSID\$CLSID" -Value "AlenaFaceCP" | Out-Null
        New-Item -Force "HKLM:\SOFTWARE\Classes\CLSID\$CLSID\InprocServer32" -Value $DLL | Out-Null
        Set-ItemProperty "HKLM:\SOFTWARE\Classes\CLSID\$CLSID\InprocServer32" -Name ThreadingModel -Value Apartment
        New-Item -Force "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Authentication\Credential Providers\$CLSID" -Value "AlenaFaceCP" | Out-Null
        Пиши "установлен: $DLL"
    }
    "снять" {
        Remove-Item -Force -ErrorAction SilentlyContinue "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Authentication\Credential Providers\$CLSID"
        Remove-Item -Recurse -Force -ErrorAction SilentlyContinue "HKLM:\SOFTWARE\Classes\CLSID\$CLSID"
        Пиши "снят (регистрация убрана, файлы на месте)"
    }
    "пароль" {
        if ($Логин -notmatch '^[\w\-\p{L}]{1,64}$' -or -not $Пароль64) { throw "нужно: пароль <логин> <base64>" }
        Add-Type -AssemblyName System.Security
        $b = [Convert]::FromBase64String($Пароль64)
        $enc = [System.Security.Cryptography.ProtectedData]::Protect($b, $null, [System.Security.Cryptography.DataProtectionScope]::LocalMachine)
        [Array]::Clear($b, 0, $b.Length)
        [IO.File]::WriteAllBytes((Join-Path $Папка "users\$Логин.dat"), $enc)
        Пиши "пароль записан: $Логин"
    }
    "войти" {
        if (-not (Test-Path (Join-Path $Папка "users\$Логин.dat"))) { Пиши "нет пароля для $Логин"; break }
        # 04.12.2026, хозяин: «пускай молчит 2 минуты» — человек сам вышел из сеанса и остался перед камерой: не впускать
        # обратно 120 с. Выход — событие Winlogon 7002 (User Logoff Notification) в журнале System, пишется по умолчанию.
        try {
            $sid = (New-Object Security.Principal.NTAccount("ALENA", $Логин)).Translate([Security.Principal.SecurityIdentifier]).Value
            $вышел = Get-WinEvent -FilterHashtable @{ LogName = 'System'; ProviderName = 'Microsoft-Windows-Winlogon'; Id = 7002; StartTime = (Get-Date).AddSeconds(-120) } -ErrorAction SilentlyContinue |
                Where-Object { $_.Properties.Count -gt 1 -and "$($_.Properties[1].Value)" -eq $sid } | Select-Object -First 1
            if ($вышел) { Пиши "войти ${Логин}: сам вышел в $($вышел.TimeCreated.ToString('HH:mm:ss')) — молчу 2 минуты"; break }
        } catch { }
        $к = Консоль
        if (-not $к.ЭкранВхода) { Пиши "войти ${Логин}: на экране работает $($к.Пользователь) — не перебиваю"; break }
        if ($к.Пользователь -and $к.Пользователь -notlike "*\$Логин") {
            tsdiscon $к.Сеанс 2>$null
            Пиши "войти ${Логин}: заблокированный сеанс $($к.Пользователь) отключён (остался в фоне)"
            Start-Sleep -Seconds 3
        }
        [IO.File]::WriteAllText((Join-Path $Папка "trigger.txt"), $Логин, (New-Object Text.UTF8Encoding $false))
        Пиши "войти ${Логин}: команда модулю"
    }
    default {
        $к = Консоль
        "модуль: " + $(if (Test-Path "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Authentication\Credential Providers\$CLSID") { "зарегистрирован" } else { "не зарегистрирован" })
        "пароли: " + ((Get-ChildItem (Join-Path $Папка "users") -Filter *.dat -ErrorAction SilentlyContinue | ForEach-Object BaseName) -join ", ")
        "консоль: сеанс $($к.Сеанс), экран входа: $($к.ЭкранВхода), пользователь: $($к.Пользователь)"
        "сеансы:"; query session 2>$null
    }
}
