#include "pch.h"
#include "CCGSLConPty.h"
#include "CCGSLCommon.h"

namespace ccgsl {

namespace {

constexpr DWORD kExtendedStartupinfoPresent = 0x00080000;
constexpr DWORD kProcThreadAttributePseudoconsole = 0x00020016;
constexpr DWORD kCreateUnicodeEnvironment = 0x00000400;
constexpr DWORD kPseudoConsoleWin32InputMode = 0x00000002;
constexpr DWORD kStillActive = 259;

} // namespace

bool CCGSLConPty::isSupported()
{
    static bool supported = ([]() {
        HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
        return k32 && GetProcAddress(k32, "CreatePseudoConsole") != nullptr;
    })();
    return supported;
}

CCGSLConPty::~CCGSLConPty()
{
    close();
}

bool CCGSLConPty::start(const std::vector<std::wstring>& command, const std::wstring& cwd, Mode mode,
                        int cols, int rows)
{
    m_error.clear();
    if (command.empty()) {
        m_error = "command is empty";
        return false;
    }
    if (mode == Mode::ConPty && isSupported()) {
        m_mode = Mode::ConPty;
        return startConPty(command, cwd, cols, rows);
    }
    m_mode = Mode::PlainPipe;
    return startPlainPipe(command, cwd);
}

bool CCGSLConPty::startPlainPipe(const std::vector<std::wstring>& command, const std::wstring& cwd)
{
    const std::wstring cmdline = buildWindowsCmdline(command);

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE inputRead = INVALID_HANDLE_VALUE;
    HANDLE inputWrite = INVALID_HANDLE_VALUE;
    HANDLE outputRead = INVALID_HANDLE_VALUE;
    HANDLE outputWrite = INVALID_HANDLE_VALUE;

    if (!CreatePipe(&inputRead, &inputWrite, &sa, 0)) {
        m_error = lastErrorText("CreatePipe(input) failed");
        return false;
    }
    if (!CreatePipe(&outputRead, &outputWrite, &sa, 0)) {
        m_error = lastErrorText("CreatePipe(output) failed");
        CloseHandle(inputRead);
        CloseHandle(inputWrite);
        return false;
    }
    SetHandleInformation(inputWrite, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(outputRead, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = inputRead;
    si.hStdOutput = outputWrite;
    si.hStdError = outputWrite;

    PROCESS_INFORMATION pi{};
    std::wstring cmdMutable = cmdline;
    if (!CreateProcessW(nullptr, cmdMutable.data(), nullptr, nullptr, TRUE, 0, nullptr,
                        cwd.empty() ? nullptr : cwd.c_str(), &si, &pi)) {
        m_error = lastErrorText("CreateProcessW failed");
        CloseHandle(inputRead);
        CloseHandle(inputWrite);
        CloseHandle(outputRead);
        CloseHandle(outputWrite);
        return false;
    }
    CloseHandle(inputRead);
    CloseHandle(outputWrite);
    CloseHandle(pi.hThread);

    m_hProcess = pi.hProcess;
    m_pid = pi.dwProcessId;
    m_inputWrite = inputWrite;
    m_outputRead = outputRead;
    m_hpc = INVALID_HANDLE_VALUE;
    m_closed = false;
    return true;
}

bool CCGSLConPty::startConPty(const std::vector<std::wstring>& command, const std::wstring& cwd, int cols, int rows)
{
    const std::wstring cmdline = buildWindowsCmdline(command);

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE inputRead = INVALID_HANDLE_VALUE;
    HANDLE inputWrite = INVALID_HANDLE_VALUE;
    HANDLE outputRead = INVALID_HANDLE_VALUE;
    HANDLE outputWrite = INVALID_HANDLE_VALUE;

    if (!CreatePipe(&inputRead, &inputWrite, &sa, 0)) {
        m_error = lastErrorText("CreatePipe(input) failed");
        return false;
    }
    if (!CreatePipe(&outputRead, &outputWrite, &sa, 0)) {
        m_error = lastErrorText("CreatePipe(output) failed");
        CloseHandle(inputRead);
        CloseHandle(inputWrite);
        return false;
    }

    COORD size;
    size.X = static_cast<SHORT>(cols);
    size.Y = static_cast<SHORT>(rows);
    HRESULT hr = CreatePseudoConsole(size, inputRead, outputWrite, kPseudoConsoleWin32InputMode, &m_hpc);
    if (FAILED(hr)) {
        hr = CreatePseudoConsole(size, inputRead, outputWrite, 0, &m_hpc);
    }
    if (FAILED(hr)) {
        char buf[64];
        snprintf(buf, sizeof(buf), "CreatePseudoConsole failed (HRESULT 0x%08lX)", static_cast<unsigned long>(hr));
        m_error = buf;
        CloseHandle(inputRead);
        CloseHandle(inputWrite);
        CloseHandle(outputRead);
        CloseHandle(outputWrite);
        return false;
    }

    CloseHandle(inputRead);
    CloseHandle(outputWrite);

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);

    SIZE_T attrListSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrListSize);
    si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(
        HeapAlloc(GetProcessHeap(), 0, attrListSize));
    if (!si.lpAttributeList
        || !InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &attrListSize)) {
        m_error = lastErrorText("InitializeProcThreadAttributeList failed");
        ClosePseudoConsole(m_hpc);
        m_hpc = INVALID_HANDLE_VALUE;
        CloseHandle(inputWrite);
        CloseHandle(outputRead);
        return false;
    }
    if (!UpdateProcThreadAttribute(si.lpAttributeList, 0, kProcThreadAttributePseudoconsole, m_hpc,
                                   sizeof(m_hpc), nullptr, nullptr)) {
        m_error = lastErrorText("UpdateProcThreadAttribute failed");
        DeleteProcThreadAttributeList(si.lpAttributeList);
        HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
        ClosePseudoConsole(m_hpc);
        m_hpc = INVALID_HANDLE_VALUE;
        CloseHandle(inputWrite);
        CloseHandle(outputRead);
        return false;
    }

    PROCESS_INFORMATION pi{};
    std::wstring cmdMutable = cmdline;
    if (!CreateProcessW(nullptr, cmdMutable.data(), nullptr, nullptr, FALSE,
                        kExtendedStartupinfoPresent | kCreateUnicodeEnvironment, nullptr,
                        cwd.empty() ? nullptr : cwd.c_str(), &si.StartupInfo, &pi)) {
        m_error = lastErrorText("CreateProcessW failed");
        DeleteProcThreadAttributeList(si.lpAttributeList);
        HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
        ClosePseudoConsole(m_hpc);
        m_hpc = INVALID_HANDLE_VALUE;
        CloseHandle(inputWrite);
        CloseHandle(outputRead);
        return false;
    }
    DeleteProcThreadAttributeList(si.lpAttributeList);
    HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
    CloseHandle(pi.hThread);

    m_hProcess = pi.hProcess;
    m_pid = pi.dwProcessId;
    m_inputWrite = inputWrite;
    m_outputRead = outputRead;
    m_closed = false;
    return true;
}

bool CCGSLConPty::isRunning() const
{
    if (m_closed || m_hProcess == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD code = 0;
    if (!GetExitCodeProcess(m_hProcess, &code)) {
        return false;
    }
    return code == kStillActive;
}

DWORD CCGSLConPty::exitCode() const
{
    if (m_closed || m_hProcess == INVALID_HANDLE_VALUE) {
        return 0;
    }
    DWORD code = 0;
    if (!GetExitCodeProcess(m_hProcess, &code)) {
        return 0;
    }
    return code;
}

bool CCGSLConPty::writeInput(const std::string& data)
{
    if (m_closed || m_inputWrite == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD written = 0;
    return WriteFile(m_inputWrite, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) != FALSE;
}

std::string CCGSLConPty::readOutput()
{
    std::string result;
    if (m_closed || m_outputRead == INVALID_HANDLE_VALUE) {
        return result;
    }
    for (;;) {
        DWORD available = 0;
        if (!PeekNamedPipe(m_outputRead, nullptr, 0, nullptr, &available, nullptr) || available == 0) {
            break;
        }
        std::string chunk(available, '\0');
        DWORD read = 0;
        if (!ReadFile(m_outputRead, chunk.data(), available, &read, nullptr) || read == 0) {
            break;
        }
        chunk.resize(read);
        result.append(chunk);
        if (result.size() > 1024 * 1024) {
            break; // starvation guard
        }
    }
    return result;
}

void CCGSLConPty::terminate()
{
    if (!m_closed && m_hProcess != INVALID_HANDLE_VALUE) {
        TerminateProcess(m_hProcess, 1);
    }
}

void CCGSLConPty::close()
{
    if (m_closed) {
        return;
    }
    if (m_hpc != INVALID_HANDLE_VALUE) {
        ClosePseudoConsole(m_hpc);
        m_hpc = INVALID_HANDLE_VALUE;
    }
    m_closed = true;
    if (m_inputWrite != INVALID_HANDLE_VALUE) {
        CloseHandle(m_inputWrite);
        m_inputWrite = INVALID_HANDLE_VALUE;
    }
    if (m_outputRead != INVALID_HANDLE_VALUE) {
        CloseHandle(m_outputRead);
        m_outputRead = INVALID_HANDLE_VALUE;
    }
    if (m_hProcess != INVALID_HANDLE_VALUE) {
        CloseHandle(m_hProcess);
        m_hProcess = INVALID_HANDLE_VALUE;
    }
}

} // namespace ccgsl
