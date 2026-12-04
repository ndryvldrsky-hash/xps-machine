// Вход по лицу — модуль входа Windows (credential provider) для XPS. 04.12.2026, хозяин: «надо делать вариант определения лица
// через Frigate, будут пользователи Андрей, Федерико, Арон и Серёга… обычные, не админы», выбран полный вариант (свой модуль входа).
//
// Как работает: на экране входа/блокировки LogonUI (от SYSTEM) грузит этот DLL. Поток-сторож раз в 500 мс смотрит файл
// %ProgramData%\AlenaFace\trigger.txt (его пишет alena_face.ps1 от SYSTEM по команде HA, когда Frigate узнал лицо на камере XPS).
// В файле — логин домена. Пароль — %ProgramData%\AlenaFace\users\<логин>.dat, DPAPI машины (CryptProtectData LOCAL_MACHINE),
// каталог закрыт ACL (SYSTEM и Администраторы). Нашёл — сообщает LogonUI CredentialsChanged, наша плитка становится плиткой по
// умолчанию с автовходом, GetSerialization отдаёт KERB_INTERACTIVE_UNLOCK_LOGON (домен ALENA). Обычный вход паролем не трогается.
// Любая ошибка — плитка молча «не готова», журнал %ProgramData%\AlenaFace\cp.log. Снять: alena_face.ps1 снять (удаляет регистрацию).
#define WIN32_LEAN_AND_MEAN
#define SECURITY_WIN32
#include <windows.h>
#include <ntsecapi.h>
#include <security.h>
#include <credentialprovider.h>
#include <wincrypt.h>
#include <shlobj.h>
#include <new>
#include <string>

// {6B3B6A42-6E2B-4C41-9A0F-41C3A1E5F0A1}
static const CLSID CLSID_AlenaFace = {0x6b3b6a42, 0x6e2b, 0x4c41, {0x9a, 0x0f, 0x41, 0xc3, 0xa1, 0xe5, 0xf0, 0xa1}};
static const wchar_t* ДОМЕН = L"ALENA";

static LONG g_ссылок = 0;
static HINSTANCE g_dll = nullptr;

static std::wstring Папка() {
    PWSTR p = nullptr;
    std::wstring r = L"C:\\ProgramData";
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramData, 0, nullptr, &p)) && p) r = p;
    if (p) CoTaskMemFree(p);
    return r + L"\\AlenaFace";
}

static void Журнал(const std::wstring& s) {
    std::wstring f = Папка() + L"\\cp.log";
    HANDLE h = CreateFileW(f.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    SYSTEMTIME t; GetLocalTime(&t);
    wchar_t pre[64]; wsprintfW(pre, L"%04d-%02d-%02d %02d:%02d:%02d ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    std::wstring line = std::wstring(pre) + s + L"\r\n";
    int n = WideCharToMultiByte(CP_UTF8, 0, line.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (n > 1) {
        std::string u(n - 1, '\0');
        WideCharToMultiByte(CP_UTF8, 0, line.c_str(), -1, &u[0], n, nullptr, nullptr);
        DWORD w; WriteFile(h, u.data(), (DWORD)u.size(), &w, nullptr);
    }
    CloseHandle(h);
}

static bool ПрочестьФайл(const std::wstring& f, std::string& out) {
    HANDLE h = CreateFileW(f.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD size = GetFileSize(h, nullptr);
    if (size == INVALID_FILE_SIZE || size > 65536) { CloseHandle(h); return false; }
    out.resize(size);
    DWORD r = 0;
    BOOL ok = size ? ReadFile(h, &out[0], size, &r, nullptr) : TRUE;
    CloseHandle(h);
    return ok && r == size;
}

static std::wstring Utf8(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

static std::wstring Обрезать(std::wstring s) {
    if (!s.empty() && s[0] == 0xFEFF) s.erase(0, 1);
    while (!s.empty() && (s.back() == L'\r' || s.back() == L'\n' || s.back() == L' ' || s.back() == 0)) s.pop_back();
    while (!s.empty() && (s[0] == L' ')) s.erase(0, 1);
    return s;
}

// пароль: DPAPI машины, внутри UTF-8
static bool Пароль(const std::wstring& логин, std::wstring& пароль) {
    for (wchar_t c : логин) if (c == L'\\' || c == L'/' || c == L'.' || c == L':') return false;
    std::string blob;
    if (!ПрочестьФайл(Папка() + L"\\users\\" + логин + L".dat", blob) || blob.empty()) return false;
    DATA_BLOB in{(DWORD)blob.size(), (BYTE*)&blob[0]}, out{};
    if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return false;
    std::string p((char*)out.pbData, out.cbData);
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    пароль = Utf8(p);
    SecureZeroMemory(&p[0], p.size());
    return !пароль.empty();
}

// --- упаковка KERB_INTERACTIVE_UNLOCK_LOGON (как в образце Microsoft): структура + строки одним буфером, указатели — смещения
static HRESULT Упаковать(const std::wstring& домен, const std::wstring& логин, const std::wstring& пароль, bool разблокировка,
                         BYTE** ppb, DWORD* pcb) {
    DWORD cbD = (DWORD)(домен.size() * sizeof(wchar_t)), cbU = (DWORD)(логин.size() * sizeof(wchar_t)),
          cbP = (DWORD)(пароль.size() * sizeof(wchar_t));
    DWORD cb = sizeof(KERB_INTERACTIVE_UNLOCK_LOGON) + cbD + cbU + cbP;
    BYTE* b = (BYTE*)CoTaskMemAlloc(cb);
    if (!b) return E_OUTOFMEMORY;
    ZeroMemory(b, cb);
    auto* kiul = (KERB_INTERACTIVE_UNLOCK_LOGON*)b;
    KERB_INTERACTIVE_LOGON* kil = &kiul->Logon;
    kil->MessageType = разблокировка ? KerbWorkstationUnlockLogon : KerbInteractiveLogon;
    BYTE* p = b + sizeof(KERB_INTERACTIVE_UNLOCK_LOGON);
    auto put = [&](UNICODE_STRING& us, const std::wstring& s, DWORD n) {
        us.Length = us.MaximumLength = (USHORT)n;
        us.Buffer = (PWSTR)(p - b);
        if (n) memcpy(p, s.data(), n);
        p += n;
    };
    put(kil->LogonDomainName, домен, cbD);
    put(kil->UserName, логин, cbU);
    put(kil->Password, пароль, cbP);
    *ppb = b; *pcb = cb;
    return S_OK;
}

static HRESULT ПакетВхода(ULONG* pkg) {
    HANDLE lsa = nullptr;
    NTSTATUS st = LsaConnectUntrusted(&lsa);
    if (st != 0) return HRESULT_FROM_NT(st);
    LSA_STRING name;
    char neg[] = "Negotiate";
    name.Buffer = neg; name.Length = (USHORT)strlen(neg); name.MaximumLength = name.Length + 1;
    st = LsaLookupAuthenticationPackage(lsa, &name, pkg);
    LsaDeregisterLogonProcess(lsa);
    return st == 0 ? S_OK : HRESULT_FROM_NT(st);
}

static HRESULT Копия(const wchar_t* s, PWSTR* out) {
    size_t n = (wcslen(s) + 1) * sizeof(wchar_t);
    *out = (PWSTR)CoTaskMemAlloc(n);
    if (!*out) return E_OUTOFMEMORY;
    memcpy(*out, s, n);
    return S_OK;
}

enum { ПОЛЕ_ЗАГОЛОВОК = 0, ПОЛЕ_СОСТОЯНИЕ = 1, ПОЛЕЙ = 2 };

class Провайдер;

// --- плитка
class Плитка : public ICredentialProviderCredential {
    LONG ссылок = 1;
    ICredentialProviderCredentialEvents* события = nullptr;
public:
    Провайдер* провайдер;
    explicit Плитка(Провайдер* p) : провайдер(p) { InterlockedIncrement(&g_ссылок); }
    virtual ~Плитка() { if (события) события->Release(); InterlockedDecrement(&g_ссылок); }
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_ICredentialProviderCredential) { *ppv = static_cast<ICredentialProviderCredential*>(this); AddRef(); return S_OK; }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ссылок); }
    IFACEMETHODIMP_(ULONG) Release() override { LONG r = InterlockedDecrement(&ссылок); if (!r) delete this; return r; }
    IFACEMETHODIMP Advise(ICredentialProviderCredentialEvents* e) override { if (события) события->Release(); события = e; if (e) e->AddRef(); return S_OK; }
    IFACEMETHODIMP UnAdvise() override { if (события) события->Release(); события = nullptr; return S_OK; }
    IFACEMETHODIMP SetSelected(BOOL* pbAutoLogon) override;
    IFACEMETHODIMP SetDeselected() override { return S_OK; }
    IFACEMETHODIMP GetFieldState(DWORD id, CREDENTIAL_PROVIDER_FIELD_STATE* s, CREDENTIAL_PROVIDER_FIELD_INTERACTIVE_STATE* i) override {
        if (id >= ПОЛЕЙ) return E_INVALIDARG;
        *s = CPFS_DISPLAY_IN_BOTH; *i = CPFIS_NONE; return S_OK;
    }
    IFACEMETHODIMP GetStringValue(DWORD id, PWSTR* ppsz) override;
    IFACEMETHODIMP GetBitmapValue(DWORD, HBITMAP* phbmp) override { *phbmp = nullptr; return E_NOTIMPL; }
    IFACEMETHODIMP GetCheckboxValue(DWORD, BOOL*, PWSTR*) override { return E_NOTIMPL; }
    IFACEMETHODIMP GetSubmitButtonValue(DWORD, DWORD*) override { return E_NOTIMPL; }
    IFACEMETHODIMP GetComboBoxValueCount(DWORD, DWORD*, DWORD*) override { return E_NOTIMPL; }
    IFACEMETHODIMP GetComboBoxValueAt(DWORD, DWORD, PWSTR*) override { return E_NOTIMPL; }
    IFACEMETHODIMP SetStringValue(DWORD, PCWSTR) override { return E_NOTIMPL; }
    IFACEMETHODIMP SetCheckboxValue(DWORD, BOOL) override { return E_NOTIMPL; }
    IFACEMETHODIMP SetComboBoxSelectedValue(DWORD, DWORD) override { return E_NOTIMPL; }
    IFACEMETHODIMP CommandLinkClicked(DWORD) override { return E_NOTIMPL; }
    IFACEMETHODIMP GetSerialization(CREDENTIAL_PROVIDER_GET_SERIALIZATION_RESPONSE* r, CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION* cs,
                                    PWSTR* ppszOptionalStatusText, CREDENTIAL_PROVIDER_STATUS_ICON* icon) override;
    IFACEMETHODIMP ReportResult(NTSTATUS st, NTSTATUS sub, PWSTR* text, CREDENTIAL_PROVIDER_STATUS_ICON* icon) override {
        *text = nullptr; *icon = CPSI_NONE;
        wchar_t b[96]; wsprintfW(b, L"итог входа: 0x%08X / 0x%08X", (unsigned)st, (unsigned)sub); Журнал(b);
        return S_OK;
    }
};

// --- провайдер
class Провайдер : public ICredentialProvider {
    LONG ссылок = 1;
    ICredentialProviderEvents* события = nullptr;
    UINT_PTR контекст = 0;
    HANDLE поток = nullptr, стоп = nullptr;
    CRITICAL_SECTION замок;
public:
    CREDENTIAL_PROVIDER_USAGE_SCENARIO сценарий = CPUS_INVALID;
    Плитка* плитка = nullptr;
    std::wstring ждёт_логин, ждёт_пароль;   // под замком

    Провайдер() { InterlockedIncrement(&g_ссылок); InitializeCriticalSection(&замок); }
    virtual ~Провайдер() {
        Стоп();
        if (плитка) плитка->Release();
        if (события) события->Release();
        Забыть();
        DeleteCriticalSection(&замок);
        InterlockedDecrement(&g_ссылок);
    }
    void Забыть() {
        EnterCriticalSection(&замок);
        if (!ждёт_пароль.empty()) SecureZeroMemory(&ждёт_пароль[0], ждёт_пароль.size() * sizeof(wchar_t));
        ждёт_пароль.clear(); ждёт_логин.clear();
        LeaveCriticalSection(&замок);
    }
    bool Есть() { EnterCriticalSection(&замок); bool r = !ждёт_логин.empty(); LeaveCriticalSection(&замок); return r; }
    bool Взять(std::wstring& л, std::wstring& п) {
        EnterCriticalSection(&замок);
        bool r = !ждёт_логин.empty();
        if (r) { л = ждёт_логин; п = ждёт_пароль; }
        LeaveCriticalSection(&замок);
        if (r) Забыть();
        return r;
    }
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_ICredentialProvider) { *ppv = static_cast<ICredentialProvider*>(this); AddRef(); return S_OK; }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ссылок); }
    IFACEMETHODIMP_(ULONG) Release() override { LONG r = InterlockedDecrement(&ссылок); if (!r) delete this; return r; }

    IFACEMETHODIMP SetUsageScenario(CREDENTIAL_PROVIDER_USAGE_SCENARIO cpus, DWORD) override {
        if (cpus != CPUS_LOGON && cpus != CPUS_UNLOCK_WORKSTATION) return E_NOTIMPL;
        сценарий = cpus;
        if (!плитка) плитка = new (std::nothrow) Плитка(this);
        return плитка ? S_OK : E_OUTOFMEMORY;
    }
    IFACEMETHODIMP SetSerialization(const CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION*) override { return E_NOTIMPL; }
    IFACEMETHODIMP Advise(ICredentialProviderEvents* e, UINT_PTR ctx) override {
        if (события) события->Release();
        события = e; if (e) e->AddRef();
        контекст = ctx;
        Пуск();
        return S_OK;
    }
    IFACEMETHODIMP UnAdvise() override {
        Стоп();
        if (события) события->Release();
        события = nullptr;
        return S_OK;
    }
    IFACEMETHODIMP GetFieldDescriptorCount(DWORD* n) override { *n = ПОЛЕЙ; return S_OK; }
    IFACEMETHODIMP GetFieldDescriptorAt(DWORD i, CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR** pp) override {
        if (i >= ПОЛЕЙ || !pp) return E_INVALIDARG;
        auto* d = (CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR*)CoTaskMemAlloc(sizeof(CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR));
        if (!d) return E_OUTOFMEMORY;
        ZeroMemory(d, sizeof(*d));
        d->dwFieldID = i;
        d->cpft = i == ПОЛЕ_ЗАГОЛОВОК ? CPFT_LARGE_TEXT : CPFT_SMALL_TEXT;
        HRESULT hr = Копия(i == ПОЛЕ_ЗАГОЛОВОК ? L"Вход по лицу" : L"Состояние", &d->pszLabel);
        if (FAILED(hr)) { CoTaskMemFree(d); return hr; }
        *pp = d;
        return S_OK;
    }
    IFACEMETHODIMP GetCredentialCount(DWORD* n, DWORD* def, BOOL* autoLogon) override {
        *n = 1;
        bool есть = Есть();
        *def = есть ? 0 : CREDENTIAL_PROVIDER_NO_DEFAULT;
        *autoLogon = есть ? TRUE : FALSE;
        return S_OK;
    }
    IFACEMETHODIMP GetCredentialAt(DWORD i, ICredentialProviderCredential** pp) override {
        if (i != 0 || !pp || !плитка) return E_INVALIDARG;
        return плитка->QueryInterface(IID_ICredentialProviderCredential, (void**)pp);
    }

    void Пуск() {
        if (поток) return;
        стоп = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        AddRef();
        поток = CreateThread(nullptr, 0, [](LPVOID p) -> DWORD { ((Провайдер*)p)->Сторож(); ((Провайдер*)p)->Release(); return 0; }, this, 0, nullptr);
        if (!поток) Release();
    }
    void Стоп() {
        if (!поток) return;
        SetEvent(стоп);
        WaitForSingleObject(поток, 3000);
        CloseHandle(поток); поток = nullptr;
        CloseHandle(стоп); стоп = nullptr;
    }
    void Сторож() {
        std::wstring файл = Папка() + L"\\trigger.txt";
        while (WaitForSingleObject(стоп, 500) == WAIT_TIMEOUT) {
            std::string raw;
            if (!ПрочестьФайл(файл, raw)) continue;
            DeleteFileW(файл.c_str());
            std::wstring логин = Обрезать(Utf8(raw)), пароль;
            if (логин.empty() || логин.size() > 64) continue;
            if (!Пароль(логин, пароль)) { Журнал(L"нет пароля для «" + логин + L"»"); continue; }
            EnterCriticalSection(&замок);
            ждёт_логин = логин; ждёт_пароль = пароль;
            LeaveCriticalSection(&замок);
            SecureZeroMemory(&пароль[0], пароль.size() * sizeof(wchar_t));
            Журнал(L"команда войти: " + логин + (сценарий == CPUS_UNLOCK_WORKSTATION ? L" (разблокировка)" : L" (вход)"));
            if (события) события->CredentialsChanged(контекст);
        }
    }
};

IFACEMETHODIMP Плитка::SetSelected(BOOL* pbAutoLogon) { *pbAutoLogon = провайдер->Есть() ? TRUE : FALSE; return S_OK; }

IFACEMETHODIMP Плитка::GetStringValue(DWORD id, PWSTR* ppsz) {
    if (id == ПОЛЕ_ЗАГОЛОВОК) return Копия(L"Вход по лицу", ppsz);
    if (id == ПОЛЕ_СОСТОЯНИЕ) return Копия(L"Посмотрите в камеру — Алёна узнает и войдёт сама", ppsz);
    return E_INVALIDARG;
}

IFACEMETHODIMP Плитка::GetSerialization(CREDENTIAL_PROVIDER_GET_SERIALIZATION_RESPONSE* r, CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION* cs,
                                        PWSTR* ppszOptionalStatusText, CREDENTIAL_PROVIDER_STATUS_ICON* icon) {
    *ppszOptionalStatusText = nullptr; *icon = CPSI_NONE;
    std::wstring л, п;
    if (!провайдер->Взять(л, п)) {
        *r = CPGSR_NO_CREDENTIAL_NOT_FINISHED;
        Копия(L"Лицо пока не узнано. Посмотрите в камеру или войдите паролем.", ppszOptionalStatusText);
        *icon = CPSI_WARNING;
        return S_OK;
    }
    ULONG pkg = 0;
    HRESULT hr = ПакетВхода(&pkg);
    BYTE* b = nullptr; DWORD cb = 0;
    if (SUCCEEDED(hr)) hr = Упаковать(ДОМЕН, л, п, провайдер->сценарий == CPUS_UNLOCK_WORKSTATION, &b, &cb);
    SecureZeroMemory(&п[0], п.size() * sizeof(wchar_t));
    if (FAILED(hr)) {
        wchar_t e[64]; wsprintfW(e, L"сбой упаковки 0x%08X", (unsigned)hr); Журнал(e);
        *r = CPGSR_NO_CREDENTIAL_NOT_FINISHED;
        return S_OK;
    }
    cs->ulAuthenticationPackage = pkg;
    cs->clsidCredentialProvider = CLSID_AlenaFace;
    cs->cbSerialization = cb;
    cs->rgbSerialization = b;
    *r = CPGSR_RETURN_CREDENTIAL_FINISHED;
    Журнал(L"вход отдан Windows: " + л);
    return S_OK;
}

// --- COM
class Фабрика : public IClassFactory {
    LONG ссылок = 1;
public:
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_IClassFactory) { *ppv = static_cast<IClassFactory*>(this); AddRef(); return S_OK; }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ссылок); }
    IFACEMETHODIMP_(ULONG) Release() override { LONG r = InterlockedDecrement(&ссылок); if (!r) delete this; return r; }
    IFACEMETHODIMP CreateInstance(IUnknown* outer, REFIID riid, void** ppv) override {
        *ppv = nullptr;
        if (outer) return CLASS_E_NOAGGREGATION;
        auto* p = new (std::nothrow) Провайдер();
        if (!p) return E_OUTOFMEMORY;
        HRESULT hr = p->QueryInterface(riid, ppv);
        p->Release();
        return hr;
    }
    IFACEMETHODIMP LockServer(BOOL l) override { if (l) InterlockedIncrement(&g_ссылок); else InterlockedDecrement(&g_ссылок); return S_OK; }
};

extern "C" BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID) {
    if (why == DLL_PROCESS_ATTACH) { g_dll = h; DisableThreadLibraryCalls(h); }
    return TRUE;
}
extern "C" HRESULT __stdcall DllCanUnloadNow() { return g_ссылок > 0 ? S_FALSE : S_OK; }
extern "C" HRESULT __stdcall DllGetClassObject(REFCLSID clsid, REFIID riid, void** ppv) {
    *ppv = nullptr;
    if (clsid != CLSID_AlenaFace) return CLASS_E_CLASSNOTAVAILABLE;
    auto* f = new (std::nothrow) Фабрика();
    if (!f) return E_OUTOFMEMORY;
    HRESULT hr = f->QueryInterface(riid, ppv);
    f->Release();
    return hr;
}
