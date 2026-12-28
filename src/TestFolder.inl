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

// Only this lab build, only the known x86 Bully executable. Refuse to start unprotected.
bool InstallTestFolder()
{
    auto base = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr));
    auto pe = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    if (pe->FileHeader.TimeDateStamp != 0x493fea7e || pe->OptionalHeader.SizeOfImage != 0x1cf3000) return false;
    auto dir = GameDirectory() + L"TestSaves";
    if (GetConfig().backgroundTest) {
        wchar_t buf[MAX_PATH];
        auto n = GetEnvironmentVariableW(L"ARC_TEST", buf, MAX_PATH);
        if (!n || n >= MAX_PATH) return false;
        dir = std::wstring(buf) + L"\\saves";
    }
    auto attr = GetFileAttributesW((dir + L"\\Bully Scholarship Edition").c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY) || (attr & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
    attr = GetFileAttributesW(dir.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
    if (!WideCharToMultiByte(CP_ACP, 0, dir.c_str(), -1, privateDocs, MAX_PATH-50, nullptr, nullptr)) return false;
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
            if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &old)) return false;
            originalFolder = reinterpret_cast<decltype(originalFolder)>(slot->u1.Function);
            slot->u1.Function = reinterpret_cast<ULONG_PTR>(&TestFolder);
            return VirtualProtect(slot, sizeof(*slot), old, &old) != FALSE;
        }
    }
    return false;
}
}
