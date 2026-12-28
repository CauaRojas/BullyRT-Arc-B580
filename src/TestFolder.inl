#include <shlobj.h>

namespace {
char privateDocs[MAX_PATH];
decltype(&SHGetFolderPathA) originalFolder;

HRESULT WINAPI TestFolder(HWND window, int id, HANDLE token, DWORD flags, LPSTR out)
{
    if ((id & 0xff) != CSIDL_PERSONAL)
        return originalFolder(window, id, token, flags, out);
    if (!out) return E_POINTER;
    strcpy_s(out, MAX_PATH, privateDocs);
    static const bool logged = [] { BDX_INFO("Test60 private Documents: %s", privateDocs); return true; }();
    return S_OK;
}

// Keep private saves by default. Automated runs always use isolated saves.
bool UseGameSaves()
{
    return !GetConfig().backgroundTest && GetConfig().GetString("Saves", "UseGameSaves", L"0") == L"1";
}

const char* InstallTestFolder()
{
    auto base = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr));
    auto pe = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    if (pe->FileHeader.TimeDateStamp != 0x493fea7e || pe->OptionalHeader.SizeOfImage != 0x1cf3000)
        return "Unsupported Bully.exe. Use the Steam 1.200 executable.";
    if (UseGameSaves()) {
        BDX_INFO("Saves: using the game's normal Documents folder");
        return nullptr;
    }
    auto dir = GameDirectory() + L"TestSaves";
    if (GetConfig().backgroundTest) {
        wchar_t buf[MAX_PATH];
        auto n = GetEnvironmentVariableW(L"ARC_TEST", buf, MAX_PATH);
        if (!n || n >= MAX_PATH) return "ARC_TEST is empty or too long.";
        dir = std::wstring(buf) + L"\\saves";
    }
    const auto ordinaryFolder = [](const std::wstring& path) {
        const DWORD attr = GetFileAttributesW(path.c_str());
        return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) && !(attr & FILE_ATTRIBUTE_REPARSE_POINT);
    };
    if (!ordinaryFolder(dir))
        return "Private save root missing or linked. Create a regular TestSaves folder beside Bully.exe (or saves under ARC_TEST).";
    if (!ordinaryFolder(dir + L"\\Bully Scholarship Edition"))
        return "Create a regular Bully Scholarship Edition folder inside the private save root.";

    // The game uses the ANSI path. Reject substitutions that could redirect saves elsewhere.
    wchar_t roundTrip[MAX_PATH];
    if (!WideCharToMultiByte(CP_ACP, 0, dir.c_str(), -1, privateDocs, MAX_PATH - 50, nullptr, nullptr) ||
        !MultiByteToWideChar(CP_ACP, 0, privateDocs, -1, roundTrip, MAX_PATH) || dir != roundTrip)
        return "Private save path cannot be represented exactly. Use a shorter game path with plain ASCII characters.";
    auto imports = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + pe->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress);
    for (; imports->Name; ++imports) {
        if (!imports->OriginalFirstThunk) continue;
        auto name = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imports->OriginalFirstThunk);
        auto slot = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imports->FirstThunk);
        for (; name->u1.AddressOfData; ++name, ++slot) {
            if (IMAGE_SNAP_BY_ORDINAL(name->u1.Ordinal)) continue;
            auto entry = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + name->u1.AddressOfData);
            if (strcmp(entry->Name, "SHGetFolderPathA")) continue;
            DWORD old;
            if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &old))
                return "Could not enable the private Documents redirect.";
            originalFolder = reinterpret_cast<decltype(originalFolder)>(slot->u1.Function);
            slot->u1.Function = reinterpret_cast<ULONG_PTR>(&TestFolder);
            if (!VirtualProtect(slot, sizeof(*slot), old, &old))
                return "Could not restore memory protection after installing the private Documents redirect.";
            return nullptr;
        }
    }
    return "Bully.exe has no SHGetFolderPathA import. Cannot isolate saves.";
}
}
