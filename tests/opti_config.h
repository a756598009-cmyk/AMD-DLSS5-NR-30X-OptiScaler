// A setting of the running OptiScaler written through its PDB beside it, as the menu writes it from another thread
// (CustomOptional<T> = optional<T>: the value, then its flag). After <windows.h> and <dbghelp.h>.
#pragma once
#include <stdexcept>
#include <vector>

template <class T> static void SetOptiConfig(HMODULE opti, const wchar_t* setting, T value)
{
    const HANDLE process = GetCurrentProcess();
    const DWORD64 base = (DWORD64) opti;
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(opti, path, MAX_PATH);
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
    SymInitializeW(process, nullptr, FALSE); // Both fail when the test has them already
    SymLoadModuleExW(process, nullptr, path, nullptr, base, 0, nullptr, 0);

    std::vector<BYTE> storage(sizeof(SYMBOL_INFOW) + MAX_SYM_NAME * sizeof(wchar_t));
    auto symbol = (SYMBOL_INFOW*) storage.data();
    symbol->SizeOfStruct = sizeof(SYMBOL_INFOW);
    symbol->MaxNameLen = MAX_SYM_NAME;
    SYMBOL_INFOW type {};
    type.SizeOfStruct = sizeof(type);

    if (!SymFromNameW(process, L"Config::_config", symbol) || !SymGetTypeFromNameW(process, base, L"Config", &type))
        throw std::runtime_error("no PDB of OptiScaler beside its DLL");

    BYTE* config = *(BYTE**) symbol->Address;
    DWORD count = 0;
    SymGetTypeInfo(process, type.ModBase, type.TypeIndex, TI_GET_CHILDRENCOUNT, &count);
    std::vector<BYTE> list(sizeof(TI_FINDCHILDREN_PARAMS) + count * sizeof(ULONG));
    auto children = (TI_FINDCHILDREN_PARAMS*) list.data();
    children->Count = count;
    SymGetTypeInfo(process, type.ModBase, type.TypeIndex, TI_FINDCHILDREN, children);

    for (DWORD i = 0; i < count; ++i)
    {
        WCHAR* name = nullptr;
        DWORD offset = 0;

        if (!SymGetTypeInfo(process, type.ModBase, children->ChildId[i], TI_GET_SYMNAME, &name))
            continue;

        const bool found = wcscmp(name, setting) == 0 &&
                           SymGetTypeInfo(process, type.ModBase, children->ChildId[i], TI_GET_OFFSET, &offset);
        LocalFree(name);

        if (found)
        {
            *(T*) (config + offset) = value;
            config[offset + sizeof(T)] = 1;
            return;
        }
    }

    throw std::runtime_error("setting not in OptiScaler.pdb");
}
