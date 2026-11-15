#include "NativePath.h"
#include "DesktopRestart.h"
#include "text_to_text.h"
#include <array>
#include <json.hpp>
#include <sstream>
#include <thread>
#ifdef _WIN32
// clang-format off: bcrypt requires Windows SDK types to be declared first.
#include <windows.h>
#include <bcrypt.h>
// clang-format on
#endif

using namespace std;
struct DesktopRestart::Impl
{
#ifdef _WIN32
    HANDLE read = nullptr, write = nullptr, process = nullptr;
    string received, nonce;
    chrono::steady_clock::time_point deadline;
    bool ready = false, committed = false;
    ~Impl()
    {
        if (write)
            CloseHandle(write);
        if (read)
            CloseHandle(read);
        if (process)
            CloseHandle(process);
    }
#endif
};
DesktopRestart::DesktopRestart() : impl_(make_unique<Impl>())
{
}
DesktopRestart::~DesktopRestart() = default;
namespace
{
#ifdef _WIN32
struct Handle
{
    HANDLE value = nullptr;
    ~Handle()
    {
        if (value && value != INVALID_HANDLE_VALUE)
            CloseHandle(value);
    }
};
wstring Quote(wstring value)
{
    wstring result = L"\"";
    size_t slashes = 0;
    for (wchar_t c : value)
    {
        if (c == L'\\')
        {
            ++slashes;
            continue;
        }
        if (c == L'\"')
            result.append(slashes * 2 + 1, L'\\');
        else
            result.append(slashes, L'\\');
        slashes = 0;
        result += c;
    }
    result.append(slashes * 2, L'\\');
    return result + L"\"";
}
bool Write(HANDLE pipe, const string &value)
{
    const string frame = value + "\n";
    DWORD written = 0;
    return frame.size() < 32768 &&
           WriteFile(pipe, frame.data(), static_cast<DWORD>(frame.size()), &written, nullptr) &&
           written == frame.size();
}
bool Read(HANDLE pipe, string &buffer, bool &complete)
{
    complete = false;
    DWORD available = 0;
    if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr))
        return false;
    if (available)
    {
        array<char, 4096> bytes;
        DWORD read = 0;
        if (!ReadFile(pipe, bytes.data(), (min)(available, static_cast<DWORD>(bytes.size())), &read, nullptr))
            return false;
        buffer.append(bytes.data(), read);
    }
    if (buffer.size() > 32768)
        return false;
    complete = buffer.find('\n') != string::npos;
    return true;
}
#endif
} // namespace
bool DesktopRestart::Start(const NativeFs::path &executable, const vector<wstring> &arguments,
                           const AppPaths &expected, wstring &error, chrono::milliseconds timeout)
{
    error.clear();
#ifdef _WIN32
    if (impl_->process)
    {
        error = L"A restart is already pending.";
        return false;
    }
    impl_ = make_unique<Impl>(); // Also release a partially initialized earlier attempt.
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    Handle childRead, childWrite, parentHandle;
    if (!CreatePipe(&childRead.value, &impl_->write, &security, 65536) ||
        !CreatePipe(&impl_->read, &childWrite.value, &security, 65536))
    {
        error = L"Could not create the restart control channel.";
        return false;
    }
    SetHandleInformation(impl_->read, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(impl_->write, HANDLE_FLAG_INHERIT, 0);
    parentHandle.value =
        OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, TRUE, GetCurrentProcessId());
    array<unsigned char, 32> random{};
    if (!parentHandle.value || BCryptGenRandom(nullptr, random.data(), static_cast<ULONG>(random.size()),
                                               BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
    {
        error = L"Could not secure the restart handshake.";
        return false;
    }
    constexpr char hex[] = "0123456789abcdef";
    for (auto b : random)
    {
        impl_->nonce += hex[b >> 4];
        impl_->nonce += hex[b & 15];
    }
    wstring command = Quote(executable.wstring());
    for (const auto &argument : arguments)
        command += L" " + Quote(argument);
    const wstring handles = to_wstring(reinterpret_cast<uintptr_t>(childRead.value)) + L"," +
                            to_wstring(reinterpret_cast<uintptr_t>(childWrite.value)) + L"," +
                            to_wstring(reinterpret_cast<uintptr_t>(parentHandle.value));
    command += L" --restart-channel " + Quote(handles);
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    vector<unsigned char> storage(size);
    auto attributes = reinterpret_cast<PPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(attributes, 1, 0, &size))
    {
        error = L"Could not initialize restart handle inheritance.";
        return false;
    }
    HANDLE inherited[] = {childRead.value, childWrite.value, parentHandle.value};
    bool updated = UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited,
                                             sizeof(inherited), nullptr, nullptr) != FALSE;
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.lpAttributeList = attributes;
    PROCESS_INFORMATION process{};
    bool created = updated && CreateProcessW(NativePath::Io(executable).c_str(), command.data(), nullptr, nullptr, TRUE,
                                             EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr,
                                             &startup.StartupInfo, &process);
    DeleteProcThreadAttributeList(attributes);
    if (!created)
    {
        error = L"Could not launch the replacement process (error " + to_wstring(GetLastError()) + L").";
        return false;
    }
    CloseHandle(process.hThread);
    impl_->process = process.hProcess;
    auto request = nlohmann::json{{"version", 1},
                                  {"nonce", impl_->nonce},
                                  {"parent", GetCurrentProcessId()},
                                  {"profile", wstring_to_utf8(expected.profileIdentity)},
                                  {"mode", static_cast<int>(expected.mode)}};
    if (!Write(impl_->write, request.dump()))
    {
        error = L"Could not send the restart handshake.";
        return false;
    }
    impl_->deadline = chrono::steady_clock::now() + timeout;
    return true;
#else
    error = L"Automatic restart is unavailable on this platform.";
    return false;
#endif
}
RestartProgress DesktopRestart::Poll(wstring &error)
{
#ifdef _WIN32
    if (impl_->ready)
        return RestartProgress::Ready;
    bool complete = false;
    if (!impl_->process || !Read(impl_->read, impl_->received, complete))
    {
        error = L"The replacement process closed the restart channel.";
        return RestartProgress::Failed;
    }
    if (complete)
    {
        try
        {
            auto response = nlohmann::json::parse(impl_->received.substr(0, impl_->received.find('\n')));
            if (response.at("nonce") == impl_->nonce && response.at("ready") == true)
            {
                impl_->ready = true;
                return RestartProgress::Ready;
            }
            error = utf8_to_wstring(response.value("error", string("Restart preflight failed.")));
        }
        catch (...)
        {
            error = L"The restart handshake was malformed.";
        }
        return RestartProgress::Failed;
    }
    if (chrono::steady_clock::now() >= impl_->deadline ||
        WaitForSingleObject(impl_->process, 0) == WAIT_OBJECT_0)
    {
        error = L"The replacement process did not become ready within the restart deadline.";
        return RestartProgress::Failed;
    }
    return RestartProgress::Waiting;
#else
    error = L"Automatic restart is unavailable.";
    return RestartProgress::Failed;
#endif
}
bool DesktopRestart::Commit(wstring &error)
{
#ifdef _WIN32
    if (impl_->ready && Write(impl_->write, nlohmann::json{{"nonce", impl_->nonce}, {"commit", true}}.dump()))
    {
        impl_->committed = true;
        return true;
    }
#endif
    error = L"Could not commit the restart handoff.";
    return false;
}
bool DesktopRestart::Accept(const wstring &channel, const AppPathRequest &request,
                            const NativeFs::path &executable, wstring &error,
                            chrono::milliseconds parentTimeout)
{
    error.clear();
#ifdef _WIN32
    Handle input, output, parent;
    try
    {
        wistringstream text(channel);
        wstring part;
        vector<uintptr_t> handles;
        while (getline(text, part, L','))
        {
            size_t used = 0;
            auto h = stoull(part, &used);
            if (used != part.size() || !h)
                throw runtime_error("Invalid handle");
            handles.push_back(h);
        }
        if (handles.size() != 3 || handles[0] == handles[1] || handles[0] == handles[2] ||
            handles[1] == handles[2])
            throw runtime_error("Invalid channel");
        input.value = reinterpret_cast<HANDLE>(handles[0]);
        output.value = reinterpret_cast<HANDLE>(handles[1]);
        parent.value = reinterpret_cast<HANDLE>(handles[2]);
        DWORD inFlags = 0, outFlags = 0, parentFlags = 0;
        if (!GetHandleInformation(input.value, &inFlags) || !GetHandleInformation(output.value, &outFlags) ||
            !GetHandleInformation(parent.value, &parentFlags) || !(inFlags & HANDLE_FLAG_INHERIT) ||
            !(outFlags & HANDLE_FLAG_INHERIT) || !(parentFlags & HANDLE_FLAG_INHERIT) ||
            GetFileType(input.value) != FILE_TYPE_PIPE || GetFileType(output.value) != FILE_TYPE_PIPE ||
            !GetProcessId(parent.value))
            throw runtime_error("Unverified inherited channel");
        // Prevent these capabilities from leaking into normal tool processes.
        SetHandleInformation(input.value, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(output.value, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(parent.value, HANDLE_FLAG_INHERIT, 0);
        auto receive = [&](string &buffer) {
            auto deadline = chrono::steady_clock::now() + chrono::seconds(10);
            bool complete = false;
            while (!complete)
            {
                if (!Read(input.value, buffer, complete) || chrono::steady_clock::now() >= deadline)
                    return false;
                if (!complete)
                    this_thread::sleep_for(chrono::milliseconds(10));
            }
            return true;
        };
        string buffer;
        if (!receive(buffer))
            throw runtime_error("Restart handshake timed out");
        auto message = nlohmann::json::parse(buffer.substr(0, buffer.find('\n')));
        buffer.erase(0, buffer.find('\n') + 1);
        const auto nonce = message.at("nonce").get<string>();
        if (message.at("version") != 1 || nonce.size() != 64 ||
            message.at("parent").get<DWORD>() != GetProcessId(parent.value))
            throw runtime_error("Invalid restart credential");
        AppPaths paths;
        wstring pathError;
        bool valid = ResolveAppPaths(request, executable, paths, pathError, false) &&
                     message.at("profile") == wstring_to_utf8(paths.profileIdentity) &&
                     message.at("mode") == static_cast<int>(paths.mode);
        if (!valid && pathError.empty())
            pathError = L"The replacement Profile identity or mode changed.";
        if (!Write(output.value,
                   nlohmann::json{{"nonce", nonce}, {"ready", valid}, {"error", wstring_to_utf8(pathError)}}
                       .dump()) ||
            !valid)
            throw runtime_error("Profile preflight failed");
        if (!receive(buffer))
            throw runtime_error("Restart was aborted before commit");
        auto commit = nlohmann::json::parse(buffer.substr(0, buffer.find('\n')));
        if (commit.at("nonce") != nonce || commit.at("commit") != true)
            throw runtime_error("Restart commit was rejected");
        if (WaitForSingleObject(parent.value, static_cast<DWORD>(parentTimeout.count())) != WAIT_OBJECT_0)
            throw runtime_error("The previous instance did not exit within 60 seconds");
        return true;
    }
    catch (const exception &e)
    {
        error = L"Restart failed: " + utf8_to_wstring(e.what());
        return false;
    }
#else
    error = L"Restart handoff is only available on Windows.";
    return false;
#endif
}
