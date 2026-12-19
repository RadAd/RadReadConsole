#pragma once

#ifdef __cplusplus
extern "C" {
#endif

BOOL RadWriteConsole(
    _In_ HANDLE hConsoleOutput,
    _In_reads_(nNumberOfCharsToWrite) CONST VOID* lpBuffer,
    _In_ DWORD nNumberOfCharsToWrite,
    _Out_opt_ LPDWORD lpNumberOfCharsWritten,   // Could be more than nNumberOfCharsToWrite due to double-width characters
    _Reserved_ LPVOID lpReserved
);

BOOL RadWriteConsoleOutputCharacter(
    _In_ HANDLE hConsoleOutput,
    _In_reads_(nLength) LPCWSTR lpCharacter,
    _In_ DWORD nLength,
    _In_ COORD dwWriteCoord,
    _Out_ LPDWORD lpNumberOfCharsWritten        // Could be more than nNumberOfCharsToWrite due to double-width characters
);

void ExpandAlias(LPDWORD lpNumberOfCharsRead, LPTSTR lpCharBuffer, DWORD nNumberOfCharsToRead);

BOOL RadReadConsole(
    _In_ HANDLE hConsoleInput,
    _Inout_updates_bytes_to_(nNumberOfCharsToRead * sizeof(TCHAR), *lpNumberOfCharsRead * sizeof(TCHAR%)) LPVOID lpBuffer,
    _In_ DWORD nNumberOfCharsToRead,
    _Out_ _Deref_out_range_(<= , nNumberOfCharsToRead) LPDWORD lpNumberOfCharsRead,
    _In_opt_ PCONSOLE_READCONSOLE_CONTROL pInputControl
);

BOOL WriteHistory(_In_ HANDLE hOutput);

// Colours the line being edited: fills attributes[0..length) for line[0..length).
// attributes starts filled with defaultAttribute, the console's attribute when the edit began.
typedef void (*RadHighlightFunc)(_In_reads_(length) LPCWSTR line, _In_ DWORD length, _Inout_updates_(length) WORD* attributes, _In_ WORD defaultAttribute);

// Set the function RadReadConsole calls after each change to the line, or nullptr for none
void RadSetHighlight(_In_opt_ RadHighlightFunc highlight);

#ifdef __cplusplus
}
#endif
