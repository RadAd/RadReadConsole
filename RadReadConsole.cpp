#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <tchar.h>
#include <crtdbg.h>
#include <shlwapi.h>
#include <stdio.h>

#include <string>
#include <deque>
#include <mutex>
#include <vector>
#include <memory>
#include <algorithm>

#include "RadReadConsole.h"

#define ARRAY_X(a) (a), ARRAYSIZE(a)
#define BUFFER_X(p, s, o) (p) + (o), (*s) - (o)

#ifdef UNICODE
#define tmemmove wmemmove
#define tmemcpy wmemcpy
#define tmemset wmemset
#define tChar UnicodeChar
#define tstring wstring
#else
#define tmemmove memmove
#define tmemcpy memcpy
#define tmemset memset
#define tChar AsciiChar
#define tstring string
#endif

namespace
{
    class SaveConsoleMode
    {
    public:
        SaveConsoleMode(HANDLE hConsoleHandle)
            : m_hConsoleHandle(hConsoleHandle), m_dwMode(0)
        {
            if (!GetConsoleMode(m_hConsoleHandle, &m_dwMode))
                OutputDebugString(TEXT("Error GetConsoleMode\n"));
        }

        ~SaveConsoleMode()
        {
            if (!SetConsoleMode(m_hConsoleHandle, m_dwMode))
                OutputDebugString(TEXT("Error SetConsoleMode\n"));
        }

        DWORD mode() const { return m_dwMode; }

    private:
        HANDLE m_hConsoleHandle;
        DWORD m_dwMode;
    };

    struct HANDLE_Deleter
    {
        typedef HANDLE pointer;
        void operator()(HANDLE h) { CloseHandle(h); }
    };

    template <class T, class U>
    class unique_ptr_ptr
    {
    public:
        typedef std::unique_ptr<T, U> unique_ptr;

        unique_ptr_ptr(unique_ptr& up)
            : up(up), p(nullptr)
        {}

        ~unique_ptr_ptr()
        {
            up.reset(p);
        }

        operator typename unique_ptr::pointer* ()
        {
            return &p;
        }

    private:
        unique_ptr& up;
        typename unique_ptr::pointer p;
    };

    template<class T, class U>
    typename unique_ptr_ptr<T, U> operator&(std::unique_ptr<T, U>& up)
    {
        return unique_ptr_ptr<T, U>(up);
    }

    BOOL CreateProcess(_Inout_opt_ LPTSTR lpCommandLine, _Out_ LPPROCESS_INFORMATION lpProcessInformation, _Out_ PHANDLE phInputWritePipe, _Out_ PHANDLE phOutputReadPipe)
    {
        SECURITY_ATTRIBUTES sa = { sizeof(SECURITY_ATTRIBUTES) };
        sa.bInheritHandle = TRUE;

        std::unique_ptr<HANDLE, HANDLE_Deleter> hInputReadPipe;
        std::unique_ptr<HANDLE, HANDLE_Deleter> hInputWritePipe;
        if (!CreatePipe(&hInputReadPipe, &hInputWritePipe, &sa, 0))
            return FALSE;
        if (!SetHandleInformation(hInputWritePipe.get(), HANDLE_FLAG_INHERIT, 0))
            return FALSE;

        std::unique_ptr<HANDLE, HANDLE_Deleter> hOutputWritePipe;
        std::unique_ptr<HANDLE, HANDLE_Deleter> hOutputReadPipe;
        if (!CreatePipe(&hOutputReadPipe, &hOutputWritePipe, &sa, 0))
            return FALSE;
        if (!SetHandleInformation(hOutputReadPipe.get(), HANDLE_FLAG_INHERIT, 0))
            return FALSE;

        STARTUPINFO si = { sizeof(STARTUPINFO) };
        si.dwFlags |= STARTF_USESTDHANDLES;
        si.hStdInput = hInputReadPipe.get();
        si.hStdOutput = hOutputWritePipe.get();
        si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        if (!CreateProcess(nullptr, lpCommandLine, nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, lpProcessInformation))
            return FALSE;

        *phInputWritePipe = hInputWritePipe.release();
        *phOutputReadPipe = hOutputReadPipe.release();

        return TRUE;
    }

    // Escapes text to go inside "quotes" in a command line, by the rules of CommandLineToArgvW and the C runtime:
    // a " becomes \", and backslashes before a " or at the end (before the closing quote) are doubled.
    std::tstring EscapeForQuotes(const std::tstring& text)
    {
        std::tstring escaped;
        size_t backslashes = 0;
        for (const TCHAR c : text)
        {
            if (c == TEXT('\\'))
                ++backslashes;
            else
            {
                if (c == TEXT('"'))
                    escaped.append(backslashes + 1, TEXT('\\'));
                backslashes = 0;
            }
            escaped += c;
        }
        escaped.append(backslashes, TEXT('\\'));
        return escaped;
    }

    // Sets an environment variable until the end of the scope, then puts back what was there.
    class SetEnvironmentVariableScoped
    {
    public:
        SetEnvironmentVariableScoped(LPCTSTR name, LPCTSTR value)
            : m_name(name)
        {
            const DWORD len = GetEnvironmentVariable(name, nullptr, 0);
            if (len > 0)
            {
                std::vector<TCHAR> old(len);
                const DWORD got = GetEnvironmentVariable(name, old.data(), len);
                if (got < len)
                {
                    m_old.assign(old.data(), got);
                    m_had = true;
                }
            }
            SetEnvironmentVariable(name, value);
        }
        ~SetEnvironmentVariableScoped()
        {
            SetEnvironmentVariable(m_name.c_str(), m_had ? m_old.c_str() : nullptr);
        }
        SetEnvironmentVariableScoped(const SetEnvironmentVariableScoped&) = delete;
        SetEnvironmentVariableScoped& operator=(const SetEnvironmentVariableScoped&) = delete;

    private:
        std::tstring m_name;
        std::tstring m_old;
        bool m_had = false;
    };

    BOOL WriteFileANSI(HANDLE hFile, _In_NLS_string_(cchWideChar)LPCWCH lpWideCharStr, int cchWideChar = -1)
    {
        CHAR szAnsiCharStr[1024];
        int bytes = WideCharToMultiByte(CP_ACP, 0, lpWideCharStr, cchWideChar, szAnsiCharStr, ARRAYSIZE(szAnsiCharStr), nullptr, nullptr);
        DWORD dwWritten;
        return WriteFile(hFile, szAnsiCharStr, bytes, &dwWritten, NULL);
    }

    // Reads everything until the writer closes the pipe, and converts it to lpWideCharStr, null terminated.
    // Text that doesn't fit in cchWideChar - 1 characters is cut off.
    BOOL ReadFileANSI(HANDLE hFile, _Out_writes_z_(cchWideChar) LPWCH lpWideCharStr, int cchWideChar, LPDWORD pchars)
    {
        if (pchars)
            *pchars = 0;
        if (lpWideCharStr == nullptr || cchWideChar <= 0)
            return FALSE;
        lpWideCharStr[0] = L'\0';

        std::string ansi;
        for (;;)
        {
            CHAR szAnsiCharStr[1024];
            DWORD dwRead = 0;
            if (!ReadFile(hFile, szAnsiCharStr, ARRAYSIZE(szAnsiCharStr), &dwRead, NULL) || dwRead == 0)
                break;  // ERROR_BROKEN_PIPE: the writer is done
            ansi.append(szAnsiCharStr, dwRead);
        }
        if (ansi.empty())
            return TRUE;

        const int required = MultiByteToWideChar(CP_ACP, 0, ansi.data(), (int) ansi.size(), nullptr, 0);
        if (required <= 0)
            return FALSE;
        std::vector<WCHAR> wide(required);
        MultiByteToWideChar(CP_ACP, 0, ansi.data(), (int) ansi.size(), wide.data(), required);

        const int chars = (std::min)(required, cchWideChar - 1);
        wmemcpy_s(lpWideCharStr, cchWideChar, wide.data(), chars);
        lpWideCharStr[chars] = L'\0';
        if (pchars)
            *pchars = chars;
        return TRUE;
    }

std::deque<std::tstring> g_history;    // Newest first
// Held while g_history changes, which only the console thread does, so it can read it without; another thread
// (RadLine's history pipe) copies it under the lock with CopyHistory
std::mutex g_historyMutex;

// A copy of the history, newest first, for a thread other than the console's
std::deque<std::tstring> CopyHistory()
{
    const std::lock_guard<std::mutex> lock(g_historyMutex);
    return g_history;
}

// Lines to give the next reads, as if typed: the rest of a paste of several lines, or the commands after a doskey macro's $T
struct PendingLine
{
    std::tstring text;
    bool complete;  // Ended as if Enter was pressed, otherwise left to edit (the last line of a paste)
    bool typed;     // Added to the history and its alias expanded (not the commands after a $T)
};
std::deque<PendingLine> g_pending;


// Add a line to the history: a repeat of the last command isn't added twice
void AddHistory(const std::tstring& line)
{
    if (!g_history.empty() && g_history.front() == line)
        return;
    const std::lock_guard<std::mutex> lock(g_historyMutex);
    g_history.push_front(line);
}

// Wait for a key and return its character: for F2 and F4, which take the character to search for.
// Returns 0 for Escape or a key without a character, which cancels.
TCHAR ReadKeyChar(HANDLE hConsoleInput)
{
    INPUT_RECORD ir = {};
    DWORD read = 0;
    while (ReadConsoleInput(hConsoleInput, &ir, 1, &read))
    {
        if (ir.EventType != KEY_EVENT || !ir.Event.KeyEvent.bKeyDown)
            continue;
        switch (ir.Event.KeyEvent.wVirtualKeyCode)
        {
        case VK_SHIFT:
        case VK_CONTROL:
        case VK_MENU:
        case VK_CAPITAL:
            continue;
        case VK_ESCAPE:
            return TEXT('\0');
        default:
            return ir.Event.KeyEvent.uChar.tChar != 3 ? ir.Event.KeyEvent.uChar.tChar : TEXT('\0');   // Ctrl+C cancels too
        }
    }
    return TEXT('\0');
}

// The readline (bash) names for keys the editor already has: Ctrl+U for Ctrl+Home, Alt+B for Ctrl+Left...
// The key is changed into the one it stands for. Not a key in wakeupMask, which ends the read
// (eg Ctrl+D and Ctrl+F when cmd uses them for completion), or Ctrl+Alt (AltGr types characters).
void MapReadlineKey(KEY_EVENT_RECORD& key, const DWORD wakeupMask)
{
    const bool ctrl = (key.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) != 0;
    const bool alt = (key.dwControlKeyState & (LEFT_ALT_PRESSED | RIGHT_ALT_PRESSED)) != 0;
    if (ctrl == alt)
        return;
    const TCHAR ch = key.uChar.tChar;
    if (ch > 0 && ch < 32 && (wakeupMask & (1u << ch)) != 0)
        return;

    static const struct { bool alt; WORD from; WORD to; bool ctrl; } keys[] = {
        { false, 'U', VK_HOME, true },      // Delete to the start of the line
        { false, 'K', VK_END, true },       // Delete to the end of the line
        { false, 'W', VK_BACK, true },      // Delete the word before the cursor
        { false, 'A', VK_HOME, false },     // The start of the line
        { false, 'E', VK_END, false },      // The end of the line (RadLine puts Ctrl+E in the wake-up mask, to expand variables)
        { false, 'B', VK_LEFT, false },     // Back a character
        { false, 'F', VK_RIGHT, false },    // Forward a character
        { false, 'P', VK_UP, false },       // The previous command
        { false, 'N', VK_DOWN, false },     // The next command
        { false, 'H', VK_BACK, false },     // Backspace
        { false, 'D', VK_DELETE, false },   // Delete the character at the cursor
        { true, VK_BACK, VK_BACK, true },   // Delete the word before the cursor
        { true, 'D', VK_DELETE, true },     // Delete the word after the cursor
        { true, 'B', VK_LEFT, true },       // Back a word
        { true, 'F', VK_RIGHT, true },      // Forward a word
    };
    for (const auto& k : keys)
    {
        if (k.alt == alt && k.from == key.wVirtualKeyCode)
        {
            key.wVirtualKeyCode = k.to;
            key.uChar.tChar = TEXT('\0');
            key.dwControlKeyState &= ~(LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED | LEFT_ALT_PRESSED | RIGHT_ALT_PRESSED);
            if (k.ctrl)
                key.dwControlKeyState |= LEFT_CTRL_PRESSED;
            return;
        }
    }
}

inline bool StartsWithI(const std::tstring& s, LPCTSTR prefix, DWORD length)

{
    return s.size() >= length && _tcsnicmp(s.c_str(), prefix, length) == 0;
}

std::vector<std::tstring> split(const std::tstring& str, const TCHAR delim)
{
    std::vector<std::tstring> result;
    size_t start = 0;

    for (size_t found = str.find(delim); found != std::tstring::npos; found = str.find(delim, start))
    {
        result.emplace_back(str.begin() + start, str.begin() + found);
        start = found + 1;
    }
    if (start != str.size())
        result.emplace_back(str.begin() + start, str.end());
    return result;
}

// Shown as two characters: ^A to ^Z
inline bool IsCaretChar(const TCHAR ch)
{
    switch (ch)
    {
    case TEXT('\0'):
    case TEXT('\r'):
    case TEXT('\n'):
        return false;
    default: return ch <= 26;
    }
}

// East Asian wide and full width characters and emoji, which take two cells in the console
inline bool IsWideCodePoint(const UINT32 c)
{
    static const struct { UINT32 first, last; } wide[] = {
        { 0x1100, 0x115F }, { 0x231A, 0x231B }, { 0x2329, 0x232A }, { 0x23E9, 0x23EC }, { 0x23F0, 0x23F0 }, { 0x23F3, 0x23F3 },
        { 0x25FD, 0x25FE }, { 0x2614, 0x2615 }, { 0x2648, 0x2653 }, { 0x267F, 0x267F }, { 0x2693, 0x2693 }, { 0x26A1, 0x26A1 },
        { 0x26AA, 0x26AB }, { 0x26BD, 0x26BE }, { 0x26C4, 0x26C5 }, { 0x26CE, 0x26CE }, { 0x26D4, 0x26D4 }, { 0x26EA, 0x26EA },
        { 0x26F2, 0x26F3 }, { 0x26F5, 0x26F5 }, { 0x26FA, 0x26FA }, { 0x26FD, 0x26FD }, { 0x2705, 0x2705 }, { 0x270A, 0x270B },
        { 0x2728, 0x2728 }, { 0x274C, 0x274C }, { 0x274E, 0x274E }, { 0x2753, 0x2755 }, { 0x2757, 0x2757 }, { 0x2795, 0x2797 },
        { 0x27B0, 0x27B0 }, { 0x27BF, 0x27BF }, { 0x2B1B, 0x2B1C }, { 0x2B50, 0x2B50 }, { 0x2B55, 0x2B55 },
        { 0x2E80, 0x303E }, { 0x3041, 0x33FF }, { 0x3400, 0x4DBF }, { 0x4E00, 0x9FFF }, { 0xA000, 0xA4CF }, { 0xA960, 0xA97F },
        { 0xAC00, 0xD7A3 }, { 0xF900, 0xFAFF }, { 0xFE10, 0xFE19 }, { 0xFE30, 0xFE6F }, { 0xFF00, 0xFF60 }, { 0xFFE0, 0xFFE6 },
        { 0x16FE0, 0x18CFF }, { 0x1B000, 0x1B2FF }, { 0x1F004, 0x1F004 }, { 0x1F0CF, 0x1F0CF }, { 0x1F18E, 0x1F18E },
        { 0x1F191, 0x1F19A }, { 0x1F200, 0x1F2FF }, { 0x1F300, 0x1F64F }, { 0x1F680, 0x1F6FF }, { 0x1F7E0, 0x1F7EB },
        { 0x1F90C, 0x1F9FF }, { 0x1FA70, 0x1FAFF }, { 0x20000, 0x3FFFD },
    };
    for (const auto& r : wide)
        if (c >= r.first && c <= r.last)
            return true;
    return false;
}

inline bool IsSurrogatePair(LPCTSTR lpStr, const DWORD i, const DWORD end)
{
#ifdef UNICODE
    return i + 1 < end && IS_HIGH_SURROGATE(lpStr[i]) && IS_LOW_SURROGATE(lpStr[i + 1]);
#else
    UNREFERENCED_PARAMETER(lpStr); UNREFERENCED_PARAMETER(i); UNREFERENCED_PARAMETER(end);
    return false;
#endif
}

// The cells the character at lpStr[i] takes on screen: 0 for the second half of a surrogate pair
inline DWORD GetCharCells(LPCTSTR lpStr, const DWORD i, const DWORD end)
{
    const TCHAR ch = lpStr[i];
    if (IsCaretChar(ch))
        return 2;
#ifdef UNICODE
    if (IS_LOW_SURROGATE(ch) && i > 0 && IS_HIGH_SURROGATE(lpStr[i - 1]))
        return 0;
    if (IsSurrogatePair(lpStr, i, end))
        return IsWideCodePoint(0x10000 + ((UINT32(ch) - 0xD800) << 10) + (UINT32(lpStr[i + 1]) - 0xDC00)) ? 2 : 1;
    return IsWideCodePoint(ch) ? 2 : 1;
#else
    UNREFERENCED_PARAMETER(end);
    return 1;
#endif
}

// The cells lpStr[begin, end) takes on screen.
// (Not the blank cell left by a wide character moved to the next row: see Advance for where the line is on screen.)
inline DWORD GetPrintWidth(LPCTSTR lpStr, const DWORD begin, const DWORD end)
{
    _ASSERTE(begin <= end);
    DWORD w = 0;
    for (DWORD i = begin; i < end; ++i)
        w += GetCharCells(lpStr, i, end);
    return w;
}

// The offset of the character before or after offset, keeping surrogate pairs together
inline DWORD PrevCharOffset(LPCTSTR lpStr, DWORD offset)
{
    if (offset == 0)
        return 0;
    --offset;
    if (offset > 0 && IsSurrogatePair(lpStr, offset - 1, offset + 1))
        --offset;
    return offset;
}

inline DWORD NextCharOffset(LPCTSTR lpStr, const DWORD length, DWORD offset)
{
    if (offset >= length)
        return length;
    return offset + (IsSurrogatePair(lpStr, offset, length) ? 2 : 1);
}

inline COORD GetConsoleCursorPosition(const HANDLE h)
{
    CONSOLE_SCREEN_BUFFER_INFO bi = {};
    GetConsoleScreenBufferInfo(h, &bi);
    return bi.dwCursorPosition;
}

inline SMALL_RECT GetConsoleWindow(const HANDLE h)
{
    CONSOLE_SCREEN_BUFFER_INFO bi = {};
    GetConsoleScreenBufferInfo(h, &bi);
    return bi.srWindow;
}

inline COORD Move(const HANDLE h, COORD p, SHORT d)
{
    CONSOLE_SCREEN_BUFFER_INFO bi = {};
    GetConsoleScreenBufferInfo(h, &bi);

    p.X += d;
    while (p.X < 0)
    {
        p.X += bi.dwSize.X;
        --p.Y;
    }
    while (p.X >= bi.dwSize.X)
    {
        p.X -= bi.dwSize.X;
        ++p.Y;
    }
    return p;
}

inline SHORT CalcScroll(const HANDLE h, COORD p, SHORT len)
{
    if (len < 0)
        return 0;
    const COORD endpos = Move(h, p, len);
    const SMALL_RECT srWindow = GetConsoleWindow(h);
    if (endpos.Y > srWindow.Bottom)
        return endpos.Y - srWindow.Bottom;
    else
        return 0;
}

inline DWORD StrFind(LPCTSTR lpStr, LPDWORD lpLength, DWORD offset, TCHAR ch)
{
    _ASSERTE(offset <= *lpLength);
    while (offset < *lpLength && lpStr[offset] != ch)
        ++offset;
    return offset;
}

inline void StrErase(LPTSTR lpStr, LPDWORD lpLength, DWORD offset, DWORD length)
{
    _ASSERTE(offset <= *lpLength);
    _ASSERTE((offset + length) <= *lpLength);
    tmemmove(lpStr + offset, BUFFER_X(lpStr, lpLength, offset + length));
    *lpLength -= length;
}

inline void StrInsert(LPTSTR lpStr, LPDWORD lpLength, DWORD offset, TCHAR ch)
{
    _ASSERTE(offset <= *lpLength);
    tmemmove(lpStr + offset + 1, BUFFER_X(lpStr, lpLength, offset));
    lpStr[offset] = ch;
    ++(*lpLength);
}

inline DWORD StrInsert(LPTSTR lpStr, LPDWORD lpLength, DWORD offset, LPCTSTR lpInsert)
{
    _ASSERTE(offset <= *lpLength);
    const DWORD length = DWORD(_tcslen(lpInsert));
    tmemmove(lpStr + offset + length, BUFFER_X(lpStr, lpLength, offset));
    tmemcpy(lpStr + offset, lpInsert, length);
    *lpLength += length;
    return length;
}

inline void StrOverwrite(LPTSTR lpStr, LPDWORD lpLength, DWORD offset, TCHAR ch)
{
    _ASSERTE(offset <= *lpLength);
    lpStr[offset] = ch;
    if (offset >= *lpLength)
        *lpLength = offset + 1;
}

inline void StrAppend(LPTSTR lpStr, LPDWORD lpLength, LPCTSTR text)
{
    int i = 0;
    while (text[i] != TEXT('\0'))
        lpStr[(*lpLength)++] = text[i++];
}

inline void StrCopy(LPTSTR lpStr, LPDWORD lpLength, LPCTSTR text, DWORD length)
{
    tmemcpy(lpStr, text, length);
    *lpLength = length;
}

inline DWORD StrFindPrev(LPTSTR lpStr, LPDWORD lpLength, DWORD offset, LPCTSTR find)
{
    _ASSERTE(offset <= *lpLength);
    _ASSERTE(offset > 0);

    while (offset > 0 && _tcschr(TEXT(" "), lpStr[offset - 1]) != nullptr)
        --offset;

    if (offset > 0 && _tcschr(find, lpStr[offset - 1]) != nullptr)
    {
        while (offset > 0 && _tcschr(find, lpStr[offset - 1]) != nullptr)
            --offset;
    }
    else
    {
        while (offset > 0 && lpStr[offset - 1] != TEXT(' ') && _tcschr(find, lpStr[offset - 1]) == nullptr)
            --offset;
    }
    return offset;
}

inline DWORD StrFindNext(LPTSTR lpStr, LPDWORD lpLength, DWORD offset, LPCTSTR find)
{
    _ASSERTE(offset <= *lpLength);

    if (offset <= *lpLength && _tcschr(find, lpStr[offset]) != nullptr)
    {
        while (offset < *lpLength && _tcschr(find, lpStr[offset]) != nullptr)
            ++offset;
    }
    else
    {
        while (offset < *lpLength && lpStr[offset] != TEXT(' ') && _tcschr(find, lpStr[offset]) == nullptr)
            ++offset;
    }

    while (offset < *lpLength && _tcschr(TEXT(" "), lpStr[offset]) != nullptr)
        ++offset;

    return offset;
}

// The layout of the line on screen. The console puts a wide character that would start in the last column
// on the next row, leaving that cell blank, so positions are found by walking the line from its start.
inline bool IsWideGlyph(LPCTSTR lpStr, const DWORD i, const DWORD end)
{
    return !IsCaretChar(lpStr[i]) && GetCharCells(lpStr, i, end) == 2;   // ^A can be split over two rows
}

inline SHORT GetConsoleColumns(const HANDLE h)
{
    CONSOLE_SCREEN_BUFFER_INFO bi = {};
    GetConsoleScreenBufferInfo(h, &bi);
    return bi.dwSize.X > 0 ? bi.dwSize.X : 1;
}

// Where lpStr[begin, end) ends on screen when it starts at p
inline COORD Advance(COORD p, const SHORT columns, LPCTSTR lpStr, const DWORD begin, const DWORD end)
{
    for (DWORD i = begin; i < end; ++i)
    {
        const SHORT w = SHORT(GetCharCells(lpStr, i, end));
        if (w == 0)
            continue;
        if (p.X == columns - 1 && IsWideGlyph(lpStr, i, end))
        {
            p.X = 0;    // The last cell is left blank
            ++p.Y;
        }
        p.X += w;
        while (p.X >= columns)
        {
            p.X -= columns;
            ++p.Y;
        }
    }
    return p;
}

// The cells from start to p, along the rows
inline int CellsBetween(const COORD start, const COORD p, const SHORT columns)
{
    return (p.Y - start.Y) * columns + (p.X - start.X);
}

// Where the line being edited starts on screen. Kept rather than worked out from the cursor, as a line with a blank cell
// and one starting a cell later can leave the cursor in the same place. Moved up when the console scrolls.
COORD g_lineStart = {};

// Where the line starts on screen, worked out from the cursor being at offset in it: when the read starts,
// or after something else has written to the screen. Allows for the fewest blank cells that fit.
inline COORD FindLineStart(HANDLE hOutput, LPCTSTR lpCharBuffer, const DWORD offset)
{
    CONSOLE_SCREEN_BUFFER_INFO bi = {};
    GetConsoleScreenBufferInfo(hOutput, &bi);
    const COORD cursor = bi.dwCursorPosition;
    const SHORT columns = bi.dwSize.X > 0 ? bi.dwSize.X : 1;
    const int cells = int(GetPrintWidth(lpCharBuffer, 0, offset));
    int wide = 0;
    for (DWORD i = 0; i < offset; ++i)
        if (IsWideGlyph(lpCharBuffer, i, offset))
            ++wide;

    auto back = [&](int n)
    {
        const int linear = cursor.Y * columns + cursor.X - n;
        return COORD{ SHORT(linear % columns), SHORT(linear / columns) };
    };
    // Each wide character moved to the next row adds a blank cell: the fewest that put the cursor where it is
    for (int extra = 0; extra <= wide; ++extra)
    {
        const COORD start = back(cells + extra);
        const COORD end = Advance(start, columns, lpCharBuffer, 0, offset);
        if (end.X == cursor.X && end.Y == cursor.Y)
            return start;
    }
    return back(cells);
}

// The cells the line takes on screen, blank cells included
inline int LineCells(HANDLE hOutput, LPCTSTR lpCharBuffer, const DWORD length)
{
    const SHORT columns = GetConsoleColumns(hOutput);
    return CellsBetween(g_lineStart, Advance(g_lineStart, columns, lpCharBuffer, 0, length), columns);
}

inline void ScreenMoveCursor(HANDLE hOutput, LPCTSTR lpCharBuffer, LPDWORD poffset, const DWORD newoffset)
{
    if (newoffset != *poffset)
    {
        SetConsoleCursorPosition(hOutput, Advance(g_lineStart, GetConsoleColumns(hOutput), lpCharBuffer, 0, newoffset));
    }
    *poffset = newoffset;
}

// Write the line from offset (where the cursor is) to its end, blank the cells it used to take past that
// (oldCells, from LineCells before the change) and put the cursor back at offset.
// Writing it with the cursor lets the console wrap it, and scroll if it goes past the bottom.
inline void ScreenRedrawFrom(HANDLE hOutput, LPCTSTR lpCharBuffer, const DWORD length, const DWORD offset, const int oldCells)
{
    RadWriteConsole(hOutput, lpCharBuffer + offset, length - offset, nullptr, nullptr);
    const SHORT columns = GetConsoleColumns(hOutput);
    const COORD end = GetConsoleCursorPosition(hOutput);
    // If the line went past the bottom of the buffer the console scrolled it up
    const COORD expected = Advance(g_lineStart, columns, lpCharBuffer, 0, length);
    g_lineStart.Y = SHORT(g_lineStart.Y + end.Y - expected.Y);
    const int cells = CellsBetween(g_lineStart, end, columns);
    if (oldCells > cells)
    {
        DWORD written = 0;
        FillConsoleOutputCharacter(hOutput, TEXT(' '), DWORD(oldCells - cells), end, &written);
    }
    SetConsoleCursorPosition(hOutput, Advance(g_lineStart, columns, lpCharBuffer, 0, offset));
}

inline void ScreenEraseBack(HANDLE hOutput, LPTSTR lpCharBuffer, LPDWORD lpNumberOfCharsRead, LPDWORD poffset, const DWORD length)
{
    _ASSERTE(*poffset <= *lpNumberOfCharsRead);
    _ASSERTE(length <= *poffset);
    const int oldCells = LineCells(hOutput, lpCharBuffer, *lpNumberOfCharsRead);
    ScreenMoveCursor(hOutput, lpCharBuffer, poffset, *poffset - length);
    StrErase(lpCharBuffer, lpNumberOfCharsRead, *poffset, length);
    ScreenRedrawFrom(hOutput, lpCharBuffer, *lpNumberOfCharsRead, *poffset, oldCells);
    _ASSERTE(*poffset <= *lpNumberOfCharsRead);
}

inline void ScreenEraseForward(HANDLE hOutput, LPTSTR lpCharBuffer, LPDWORD lpNumberOfCharsRead, const DWORD offset, const DWORD length)
{
    _ASSERTE(offset <= *lpNumberOfCharsRead);
    _ASSERTE(length <= (*lpNumberOfCharsRead  - offset));
    const int oldCells = LineCells(hOutput, lpCharBuffer, *lpNumberOfCharsRead);
    StrErase(lpCharBuffer, lpNumberOfCharsRead, offset, length);
    ScreenRedrawFrom(hOutput, lpCharBuffer, *lpNumberOfCharsRead, offset, oldCells);
    _ASSERTE(offset <= *lpNumberOfCharsRead);
}

// Replace the whole line, leaving the cursor at its end
inline void ScreenReplace(HANDLE hOutput, LPTSTR lpCharBuffer, LPDWORD lpNumberOfCharsRead, LPDWORD poffset, LPCTSTR lpText, const DWORD length)
{
    _ASSERTE(*poffset <= *lpNumberOfCharsRead);
    const int oldCells = LineCells(hOutput, lpCharBuffer, *lpNumberOfCharsRead);
    ScreenMoveCursor(hOutput, lpCharBuffer, poffset, 0);
    StrCopy(lpCharBuffer, lpNumberOfCharsRead, lpText, length);
    ScreenRedrawFrom(hOutput, lpCharBuffer, *lpNumberOfCharsRead, 0, oldCells);
    ScreenMoveCursor(hOutput, lpCharBuffer, poffset, *lpNumberOfCharsRead);
    _ASSERTE(*poffset <= *lpNumberOfCharsRead);
}

// Insert at the cursor, leaving the cursor after it
inline void ScreenInsert(HANDLE hOutput, LPTSTR lpCharBuffer, LPDWORD lpNumberOfCharsRead, LPDWORD poffset, LPCTSTR lpText)
{
    _ASSERTE(*poffset <= *lpNumberOfCharsRead);
    const int oldCells = LineCells(hOutput, lpCharBuffer, *lpNumberOfCharsRead);
    const DWORD length = StrInsert(lpCharBuffer, lpNumberOfCharsRead, *poffset, lpText);
    ScreenRedrawFrom(hOutput, lpCharBuffer, *lpNumberOfCharsRead, *poffset, oldCells);
    ScreenMoveCursor(hOutput, lpCharBuffer, poffset, *poffset + length);
    _ASSERTE(*poffset <= *lpNumberOfCharsRead);
}

// A box drawn over the screen, as the console's own editor shows for F7 and F9, and put back when it closes.
// It goes above or below the rows the line being edited is on (lineTop to lineBottom), where there is more room.
class PopupBox
{
public:
    PopupBox(HANDLE hOutput)
        : m_hOutput(hOutput)
    {
    }

    ~PopupBox()
    {
        if (m_open)
        {
            SMALL_RECT rc = m_rc;
            WriteConsoleOutput(m_hOutput, m_saved.data(), Size(), { 0, 0 }, &rc);
            SetConsoleCursorInfo(m_hOutput, &m_cursor);
        }
    }

    PopupBox(const PopupBox&) = delete;
    PopupBox& operator=(const PopupBox&) = delete;

    // Room for inner columns (fewer if the window is narrower) and up to maxRows rows inside the border.
    // Returns false if there isn't room for one row.
    bool Open(SHORT lineTop, SHORT lineBottom, int inner, int maxRows, LPCTSTR title)
    {
        CONSOLE_SCREEN_BUFFER_INFO bi = {};
        if (!GetConsoleScreenBufferInfo(m_hOutput, &bi))
            return false;
        const SMALL_RECT& win = bi.srWindow;

        const int above = lineTop - win.Top;
        const int below = win.Bottom - lineBottom;
        m_rows = (std::min)((std::max)(above, below) - 2, maxRows);
        m_inner = (std::min)(inner, win.Right - win.Left + 1 - 2);
        if (m_rows < 1 || m_inner < 8)
            return false;

        m_rc.Left = win.Left;
        m_rc.Right = SHORT(win.Left + m_inner + 1);
        m_rc.Top = below >= above ? SHORT(lineBottom + 1) : SHORT(lineTop - (m_rows + 2));
        m_rc.Bottom = SHORT(m_rc.Top + m_rows + 1);

        m_saved.resize(size_t(m_inner + 2) * (m_rows + 2));
        SMALL_RECT rc = m_rc;
        if (!ReadConsoleOutput(m_hOutput, m_saved.data(), Size(), { 0, 0 }, &rc))
            return false;
        m_box.resize(m_saved.size());

        normal = bi.wAttributes;
        selected = WORD((normal & 0xFF00) | ((normal & 0x0F) << 4) | ((normal & 0xF0) >> 4));

        GetConsoleCursorInfo(m_hOutput, &m_cursor);
        CONSOLE_CURSOR_INFO hidden = m_cursor;
        hidden.bVisible = FALSE;
        SetConsoleCursorInfo(m_hOutput, &hidden);
        m_open = true;

        // The border, with the title in the top
#ifdef UNICODE
        const TCHAR chH = L'\x2500', chV = L'\x2502', chTL = L'\x250C', chTR = L'\x2510', chBL = L'\x2514', chBR = L'\x2518';
#else
        const TCHAR chH = '-', chV = '|', chTL = '+', chTR = '+', chBL = '+', chBR = '+';
#endif
        const int width = m_inner + 2, height = m_rows + 2;
        for (int x = 0; x < width; ++x)
        {
            Cell(x, 0, chH, normal);
            Cell(x, height - 1, chH, normal);
        }
        for (int y = 0; y < height; ++y)
        {
            Cell(0, y, chV, normal);
            Cell(width - 1, y, chV, normal);
        }
        Cell(0, 0, chTL, normal);
        Cell(width - 1, 0, chTR, normal);
        Cell(0, height - 1, chBL, normal);
        Cell(width - 1, height - 1, chBR, normal);
        for (int i = 0; title[i] != TEXT('\0') && i + 2 < width - 1; ++i)
            Cell(i + 2, 0, title[i], normal);
        return true;
    }

    int rows() const { return m_rows; }
    int inner() const { return m_inner; }

    // Fill a row inside the border with text: from x on, padded with spaces. If it doesn't fit it ends with ...
    // A wide character takes two cells, flagged as the leading and trailing halves.
    // A control character or a surrogate pair (which a cell can't hold) is shown as ?
    void Row(int y, int x, const std::tstring& text, WORD a)
    {
#ifdef UNICODE
        const TCHAR chMore = L'\x2026';
#else
        const TCHAR chMore = '>';
#endif
        const DWORD length = DWORD(text.size());
        const bool fits = x + int(GetPrintWidth(text.c_str(), 0, length)) <= m_inner;
        for (DWORD k = 0; k < length; k = NextCharOffset(text.c_str(), length, k))
        {
            const bool other = IsCaretChar(text[k]) || IsSurrogatePair(text.c_str(), k, length);
            const int cells = other ? 1 : int(GetCharCells(text.c_str(), k, length));
            if (x + cells > (fits ? m_inner : m_inner - 1))
                break;
            if (cells == 2)
            {
                Cell(++x, y + 1, text[k], WORD(a | COMMON_LVB_LEADING_BYTE));
                Cell(++x, y + 1, text[k], WORD(a | COMMON_LVB_TRAILING_BYTE));
            }
            else
                Cell(++x, y + 1, other ? TEXT('?') : text[k], a);
        }
        if (!fits)
            Cell(++x, y + 1, chMore, a);
        while (x < m_inner)
            Cell(++x, y + 1, TEXT(' '), a);
    }

    void Show()
    {
        SMALL_RECT rc = m_rc;
        WriteConsoleOutput(m_hOutput, m_box.data(), Size(), { 0, 0 }, &rc);
    }

    WORD normal = 0;
    WORD selected = 0;

private:
    COORD Size() const { return { SHORT(m_inner + 2), SHORT(m_rows + 2) }; }

    void Cell(int x, int y, TCHAR c, WORD a)
    {
        CHAR_INFO& ci = m_box[size_t(y) * (m_inner + 2) + x];
        ci.Char.tChar = c;
        ci.Attributes = a;
    }

    HANDLE m_hOutput;
    bool m_open = false;
    SMALL_RECT m_rc = {};
    int m_rows = 0;
    int m_inner = 0;
    std::vector<CHAR_INFO> m_saved;
    std::vector<CHAR_INFO> m_box;
    CONSOLE_CURSOR_INFO m_cursor = {};
};

// Read a key for a popup: returns false for Ctrl+C or if the read fails, which close it
bool ReadPopupKey(HANDLE hInput, KEY_EVENT_RECORD& key)
{
    INPUT_RECORD ir = {};
    DWORD read = 0;
    while (ReadConsoleInput(hInput, &ir, 1, &read))
    {
        if (ir.EventType != KEY_EVENT || !ir.Event.KeyEvent.bKeyDown)
            continue;
        key = ir.Event.KeyEvent;
        return key.uChar.tChar != 3;
    }
    return false;
}

// F7 without RAD_HISTORY_PIPE: a list of the history, as the console's own editor shows.
// Oldest at the top, numbered from 0, starting on the newest. Up, Down, Page Up, Page Down, Home and End move,
// Enter picks, Esc or F7 closes it.
// Returns the index in g_history of the line picked, or -1.
int HistoryPopup(HANDLE hInput, HANDLE hOutput, SHORT lineTop, SHORT lineBottom)
{
    const int count = int(g_history.size());
    if (count == 0)
        return -1;

    const int digits = int(std::to_string(count - 1).size());
    size_t longest = 0;
    for (const std::tstring& s : g_history)
        longest = (std::max)(longest, size_t(GetPrintWidth(s.c_str(), 0, DWORD(s.size()))));

    PopupBox box(hOutput);
    if (!box.Open(lineTop, lineBottom, int(digits + 2 + (std::max)(longest, size_t(8))), (std::min)(count, 20), TEXT(" History ")))
        return -1;
    const int rows = (std::min)(count, box.rows());

    int sel = count - 1;
    int top = (std::max)(0, count - rows);
    while (true)
    {
        for (int r = 0; r < rows; ++r)
        {
            const int i = top + r;
            TCHAR number[16];
            _stprintf_s(number, TEXT("%*d: "), digits, i);
            box.Row(r, 0, number + g_history[size_t(count - 1 - i)], i == sel ? box.selected : box.normal);
        }
        box.Show();

        KEY_EVENT_RECORD key = {};
        if (!ReadPopupKey(hInput, key))
            return -1;
        switch (key.wVirtualKeyCode)
        {
        case VK_UP:     sel = (std::max)(0, sel - 1); break;
        case VK_DOWN:   sel = (std::min)(count - 1, sel + 1); break;
        case VK_PRIOR:  sel = (std::max)(0, sel - rows); break;
        case VK_NEXT:   sel = (std::min)(count - 1, sel + rows); break;
        case VK_HOME:   sel = 0; break;
        case VK_END:    sel = count - 1; break;
        case VK_RETURN: return count - 1 - sel;
        case VK_ESCAPE:
        case VK_F7:
            return -1;
        }
        if (sel < top)
            top = sel;
        else if (sel >= top + rows)
            top = sel - rows + 1;
    }
}

// F9: a box to type the number of a command, as the F7 list numbers them (0 the oldest), as the console's own editor shows.
// Enter picks, Esc closes it.
// Returns the index in g_history of the line picked, or -1.
int HistoryNumberPopup(HANDLE hInput, HANDLE hOutput, SHORT lineTop, SHORT lineBottom)
{
    const int count = int(g_history.size());
    if (count == 0)
        return -1;

    const std::tstring prompt = TEXT("Enter command number: ");
    const size_t digits = std::to_string(count - 1).size();
    PopupBox box(hOutput);
    if (!box.Open(lineTop, lineBottom, int(prompt.size() + digits + 1), 1, TEXT(" History ")))
        return -1;

    std::tstring number;
    while (true)
    {
        box.Row(0, 0, prompt + number + TEXT('_'), box.normal);
        box.Show();

        KEY_EVENT_RECORD key = {};
        if (!ReadPopupKey(hInput, key))
            return -1;
        const TCHAR ch = key.uChar.tChar;
        if (key.wVirtualKeyCode == VK_RETURN)
        {
            if (number.empty())
                return -1;
            const int n = _ttoi(number.c_str());
            return n < count ? count - 1 - n : -1;
        }
        else if (key.wVirtualKeyCode == VK_ESCAPE)
            return -1;
        else if (key.wVirtualKeyCode == VK_BACK)
        {
            if (!number.empty())
                number.pop_back();
        }
        else if (ch >= TEXT('0') && ch <= TEXT('9') && number.size() < digits)
            number += ch;
    }
}

RadHighlightFunc g_highlight = nullptr;

// Recolours the line on screen after it changes, by setting the attributes of the cells
// it occupies (the text itself isn't rewritten)
class Highlighter
{
public:
    Highlighter(HANDLE hOutput)
        : m_hOutput(hOutput)
    {
        CONSOLE_SCREEN_BUFFER_INFO bi = {};
        GetConsoleScreenBufferInfo(hOutput, &bi);
        m_defaultAttribute = bi.wAttributes;
    }

    // offset is where the cursor is in the line, to find where the line starts on screen
    void Update(LPCTSTR lpCharBuffer, const DWORD length, const DWORD offset, const bool force = false)
    {
        if (g_highlight == nullptr)
            return;
        if (!force && m_last.size() == length && m_last.compare(0, length, lpCharBuffer, length) == 0)
            return;
        m_last.assign(lpCharBuffer, length);

        std::vector<WORD> attributes(length, m_defaultAttribute);
        g_highlight(lpCharBuffer, length, attributes.data(), m_defaultAttribute);

        // One attribute per cell: a control character (^A) or a wide character takes two cells, the second half of a surrogate pair none,
        // and a wide character moved to the next row leaves a blank cell
        const COORD start = g_lineStart;
        const SHORT columns = GetConsoleColumns(m_hOutput);
        std::vector<WORD> cells;
        cells.reserve(length);
        COORD p = start;
        for (DWORD i = 0; i < length; ++i)
        {
            const COORD next = Advance(p, columns, lpCharBuffer, i, i + 1 < length && IsSurrogatePair(lpCharBuffer, i, length) ? i + 2 : i + 1);
            const int w = int(GetCharCells(lpCharBuffer, i, length));
            const int blank = CellsBetween(p, next, columns) - w;
            if (blank > 0)
                cells.insert(cells.end(), size_t(blank), m_defaultAttribute);
            cells.insert(cells.end(), size_t(w), attributes[i]);
            if (w > 0)
                p = next;
        }
        DWORD written = 0;
        if (!cells.empty())
            WriteConsoleOutputAttribute(m_hOutput, cells.data(), DWORD(cells.size()), start, &written);
        // Cells the line no longer covers (it got shorter) go back to the default
        if (m_lastWidth > cells.size())
            FillConsoleOutputAttribute(m_hOutput, m_defaultAttribute, m_lastWidth - DWORD(cells.size()), Move(m_hOutput, start, SHORT(cells.size())), &written);
        m_lastWidth = DWORD(cells.size());
    }

private:
    HANDLE m_hOutput;
    WORD m_defaultAttribute = 0;
    std::tstring m_last;
    DWORD m_lastWidth = 0;
};

}

extern "C" {

BOOL WriteHistoryANSI(_In_ HANDLE hOutput);

BOOL RadWriteConsole(
    _In_ HANDLE hConsoleOutput,
    _In_reads_(nNumberOfCharsToWrite) CONST VOID* lpBuffer,
    _In_ DWORD nNumberOfCharsToWrite,
    _Out_opt_ LPDWORD lpNumberOfCharsWritten,
    _Reserved_ LPVOID lpReserved
)
{
    LPCTSTR lpCharBuffer = (LPCTSTR) lpBuffer;
    if (lpNumberOfCharsWritten) *lpNumberOfCharsWritten = 0;
    DWORD NumberOfCharsWritten;
    DWORD begin = 0;
    for (DWORD end = begin; end < nNumberOfCharsToWrite; ++end)
        if (IsCaretChar(lpCharBuffer[end]))
        {
            if (!WriteConsole(hConsoleOutput, lpCharBuffer + begin, end - begin, &NumberOfCharsWritten, lpReserved)) return FALSE;
            if (lpNumberOfCharsWritten) *lpNumberOfCharsWritten += NumberOfCharsWritten;
            const TCHAR chevron[] = { TEXT('^'), TCHAR(TEXT('A') + lpCharBuffer[end] - 1) };
            if (!WriteConsole(hConsoleOutput, ARRAY_X(chevron), &NumberOfCharsWritten, lpReserved)) return FALSE;
            if (lpNumberOfCharsWritten) *lpNumberOfCharsWritten += NumberOfCharsWritten;
            begin = end + 1;
        }
    if (!WriteConsole(hConsoleOutput, lpCharBuffer + begin, nNumberOfCharsToWrite - begin, &NumberOfCharsWritten, lpReserved)) return FALSE;
    if (lpNumberOfCharsWritten) *lpNumberOfCharsWritten += NumberOfCharsWritten;
    return TRUE;
}

BOOL RadWriteConsoleOutputCharacter(
    _In_ HANDLE hConsoleOutput,
    _In_reads_(nLength) LPCWSTR lpCharacter,
    _In_ DWORD nLength,
    _In_ COORD dwWriteCoord,
    _Out_ LPDWORD lpNumberOfCharsWritten
)
{
    *lpNumberOfCharsWritten = 0;
    DWORD NumberOfCharsWritten;
    DWORD begin = 0;
    for (DWORD end = begin; end < nLength; ++end)
        if (IsCaretChar(lpCharacter[end]))
        {
            if (!WriteConsoleOutputCharacter(hConsoleOutput, lpCharacter + begin, end - begin, dwWriteCoord, &NumberOfCharsWritten)) return FALSE;
            dwWriteCoord = Advance(dwWriteCoord, GetConsoleColumns(hConsoleOutput), lpCharacter, begin, end);   // Where the console put the end, not characters written
            *lpNumberOfCharsWritten += NumberOfCharsWritten;
            const TCHAR chevron[] = { TEXT('^'), TCHAR(TEXT('A') + lpCharacter[end] - 1) };
            if (!WriteConsoleOutputCharacter(hConsoleOutput, ARRAY_X(chevron), dwWriteCoord, &NumberOfCharsWritten)) return FALSE;
            dwWriteCoord = Move(hConsoleOutput, dwWriteCoord, 2);
            *lpNumberOfCharsWritten += NumberOfCharsWritten;
            begin = end + 1;
        }
    if (!WriteConsoleOutputCharacter(hConsoleOutput, lpCharacter + begin, nLength - begin, dwWriteCoord, &NumberOfCharsWritten)) return FALSE;
    //dwWriteCoord = Move(hConsoleOutput, dwWriteCoord, NumberOfCharsWritten);
    *lpNumberOfCharsWritten += NumberOfCharsWritten;
    return TRUE;
}

// Replace the line with its console alias (doskey macro).
// With rest, each $T starts another command: the first is left in the buffer and the others are added to rest.
// Without, $T becomes &.
static void ExpandAliasLines(LPDWORD lpNumberOfCharsRead, LPTSTR lpCharBuffer, DWORD nNumberOfCharsToRead, std::vector<std::tstring>* rest)
{
    if (*lpNumberOfCharsRead <= 0 || lpCharBuffer[0] == TEXT(' '))
        return;

    // Whether n more characters fit, leaving room for "\r\n"
    auto fits = [&](size_t n) { return *lpNumberOfCharsRead + n + 2 <= nNumberOfCharsToRead; };

    // Find alias
    static LPTSTR lpExeName = nullptr;
    if (lpExeName == nullptr)
    {
        static TCHAR filename[MAX_PATH] = TEXT("");
        GetModuleFileName(NULL, ARRAY_X(filename));
        lpExeName = PathFindFileName(filename);
    }

    const std::vector<std::tstring> args = split(std::tstring(lpCharBuffer, *lpNumberOfCharsRead), TEXT(' ')); // TODO Avoid copy of lpCharBuffer into temp buffer

    if (GetConsoleAlias(const_cast<LPTSTR>(args[0].c_str()), lpCharBuffer, nNumberOfCharsToRead, lpExeName))
    {
        *lpNumberOfCharsRead = DWORD(_tcslen(lpCharBuffer));

        DWORD r = 0;
        while ((r = StrFind(lpCharBuffer, lpNumberOfCharsRead, r, TEXT('$'))) < *lpNumberOfCharsRead)
        {
            switch (lpCharBuffer[r + 1])
            {
            case TEXT('G'): case TEXT('g'):
                StrErase(lpCharBuffer, lpNumberOfCharsRead, r, 2);
                StrInsert(lpCharBuffer, lpNumberOfCharsRead, r, TEXT('>'));
                ++r;
                break;

            case TEXT('L'): case TEXT('l'):
                StrErase(lpCharBuffer, lpNumberOfCharsRead, r, 2);
                StrInsert(lpCharBuffer, lpNumberOfCharsRead, r, TEXT('<'));
                ++r;
                break;

            case TEXT('B'): case TEXT('b'):
                StrErase(lpCharBuffer, lpNumberOfCharsRead, r, 2);
                StrInsert(lpCharBuffer, lpNumberOfCharsRead, r, TEXT('|'));
                ++r;
                break;

            case TEXT('T'): case TEXT('t'):
                // Separate commands: split apart below, or & when the caller only takes one line
                StrErase(lpCharBuffer, lpNumberOfCharsRead, r, 2);
                StrInsert(lpCharBuffer, lpNumberOfCharsRead, r, rest != nullptr ? TEXT('\0') : TEXT('&'));
                ++r;
                break;

#if 0 // Documentation claims this to be true, my tests show otherwise
            case TEXT('$'):
                StrErase(lpCharBuffer, lpNumberOfCharsRead, r, 2);
                StrInsert(lpCharBuffer, lpNumberOfCharsRead, r, TEXT('$'));
                ++r;
                break;
#endif

            case TEXT('1'): case TEXT('2'): case TEXT('3'): case TEXT('4'): case TEXT('5'):
            case TEXT('6'): case TEXT('7'): case TEXT('8'): case TEXT('9'):
            {
                const unsigned int c = lpCharBuffer[r + 1] - TEXT('0');
                StrErase(lpCharBuffer, lpNumberOfCharsRead, r, 2);
                if (c < args.size() && fits(args[c].size()))
                    r += StrInsert(lpCharBuffer, lpNumberOfCharsRead, r, args[c].c_str());
            }
            break;

            case TEXT('*'):
                StrErase(lpCharBuffer, lpNumberOfCharsRead, r, 2);
                for (size_t c = 1; c < args.size() && fits(args[c].size() + 1); ++c)
                {
                    if (c != 1)
                    {
                        StrInsert(lpCharBuffer, lpNumberOfCharsRead, r, TEXT(' '));
                        ++r;
                    }
                    r += StrInsert(lpCharBuffer, lpNumberOfCharsRead, r, args[c].c_str());
                }
                break;

            default:
                ++r;
                break;
            }
        }

        if (rest != nullptr)
        {
            // The first command stays in the buffer, the rest (without leading spaces) are returned
            const std::tstring all(lpCharBuffer, *lpNumberOfCharsRead);
            std::vector<std::tstring> commands = split(all, TEXT('\0'));
            if (commands.empty())
                commands.emplace_back();
            *lpNumberOfCharsRead = DWORD(commands[0].size());
            for (size_t c = 1; c < commands.size(); ++c)
            {
                const size_t start = commands[c].find_first_not_of(TEXT(" \t"));
                if (start != std::tstring::npos)
                    rest->push_back(commands[c].substr(start));
            }
        }
    }
}

void ExpandAlias(LPDWORD lpNumberOfCharsRead, LPTSTR lpCharBuffer, DWORD nNumberOfCharsToRead)
{
    ExpandAliasLines(lpNumberOfCharsRead, lpCharBuffer, nNumberOfCharsToRead, nullptr);
}

struct Undo
{
    enum eType { INSERT, ERASE_FORWARD, ERASE_BACKWARD, REPLACE };
    eType type;
    DWORD offset;
    std::tstring data;
};

BOOL RadReadConsole(
    _In_ HANDLE hConsoleInput,
    _Inout_updates_bytes_to_(nNumberOfCharsToRead * sizeof(TCHAR), *lpNumberOfCharsRead * sizeof(TCHAR%)) LPVOID lpBuffer,
    _In_ DWORD nNumberOfCharsToRead,
    _Out_ _Deref_out_range_(<= , nNumberOfCharsToRead) LPDWORD lpNumberOfCharsRead,
    _In_opt_ PCONSOLE_READCONSOLE_CONTROL pInputControl
)
{
    *lpNumberOfCharsRead = 0;

    DWORD mode_input;
    if (!GetConsoleMode(hConsoleInput, &mode_input))
        OutputDebugString(TEXT("Error GetConsoleMode hConsoleInput\n"));

    if ((mode_input & (ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT)) == 0)
    {
        OutputDebugString(TEXT("Error Invalid input console mode reverting to default\n"));
        return ReadConsole(hConsoleInput, lpBuffer, nNumberOfCharsToRead, lpNumberOfCharsRead, pInputControl);
    }

    // Ctrl+C comes as a key instead of a signal while reading, so it can drop the line as the console's own editor does
    SaveConsoleMode save_mode_input(hConsoleInput);
    const bool ctrlc = (mode_input & ENABLE_PROCESSED_INPUT) != 0;
    if (ctrlc && !SetConsoleMode(hConsoleInput, mode_input & ~ENABLE_PROCESSED_INPUT))
        OutputDebugString(TEXT("Error SetConsoleMode hConsoleInput\n"));

    mode_input |= ENABLE_INSERT_MODE;

    // TODO Original only return max nNumberOfCharsToRead to buffer even though it accepts the whole line before returning. Next call returns the next characters.
    // TODO If nNumberOfCharsToRead is less than 128 seems to use an internal buffer of 128
    // TODO Original seems to use an internal buffer that is not copied to until returning

    const HANDLE hOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    SaveConsoleMode save_mode_output(hOutput);

    {
        DWORD mode_output = save_mode_output.mode();

        // ENABLE_VIRTUAL_TERMINAL_PROCESSING stops ENABLE_WRAP_AT_EOL_OUTPUT from working
        mode_output &= ~ENABLE_VIRTUAL_TERMINAL_PROCESSING;
        mode_output |= ENABLE_WRAP_AT_EOL_OUTPUT;
        if (!SetConsoleMode(hOutput, mode_output))
            OutputDebugString(TEXT("Error SetConsoleMode hOutput\n"));

        DWORD mode_output_check;
        if (!GetConsoleMode(hOutput, &mode_output_check))
            OutputDebugString(TEXT("Error GetConsoleMode hOutput\n"));

        if (mode_output_check != mode_output)
            OutputDebugString(TEXT("Error setting output console mode\n"));
    }

    CONSOLE_CURSOR_INFO cursor = {};
    GetConsoleCursorInfo(hOutput, &cursor);

    LPTSTR lpCharBuffer = (LPTSTR) lpBuffer;
    DWORD offset = 0;
    std::vector<Undo> undo;
    std::vector<Undo> redo;     // The line as it was before each undo, for Ctrl+Y

    if (pInputControl != nullptr)
    {
        _ASSERTE(pInputControl->nLength == sizeof(CONSOLE_READCONSOLE_CONTROL));

        offset = pInputControl->nInitialChars;
        *lpNumberOfCharsRead = offset;

        _ASSERT(pInputControl->dwControlKeyState == 0);
        // TODO pInputControl->dwControlKeyState
    }

    g_lineStart = FindLineStart(hOutput, lpCharBuffer, offset);

    // The line can start with text (ie after completion), colour it before any key
    Highlighter highlighter(hOutput);
    highlighter.Update(lpCharBuffer, *lpNumberOfCharsRead, offset, true);

    //lpCharBuffer[*lpNumberOfCharsRead] = TEXT('\0');
    LPCTSTR wordbreak = TEXT("/\\=[]{}()|&<>");

    auto g_history_it = g_history.end();

    // Leave room for the "\r\n" added on Enter
    const DWORD maxchars = nNumberOfCharsToRead > 2 ? nNumberOfCharsToRead - 2 : 0;

    // Replace the whole line (it can be undone) and put the cursor at newoffset
    auto SetLine = [&](std::tstring text, DWORD newoffset)
    {
        if (text.size() > maxchars)
            text.resize(maxchars);
        if (text.size() == *lpNumberOfCharsRead && text.compare(0, text.size(), lpCharBuffer, *lpNumberOfCharsRead) == 0)
        {
            ScreenMoveCursor(hOutput, lpCharBuffer, &offset, (std::min)(newoffset, *lpNumberOfCharsRead));
            return;
        }
        undo.push_back({ Undo::REPLACE, offset, std::tstring(lpCharBuffer, *lpNumberOfCharsRead) });
        ScreenReplace(hOutput, lpCharBuffer, lpNumberOfCharsRead, &offset, text.c_str(), DWORD(text.size()));
        ScreenMoveCursor(hOutput, lpCharBuffer, &offset, (std::min)(newoffset, *lpNumberOfCharsRead));
    };

    // Recall a history line, with the cursor at the end
    auto Recall = [&](const std::tstring& text)
    {
        if (*lpNumberOfCharsRead > 0 && (undo.empty() || undo.back().type != Undo::REPLACE))
            undo.push_back({ Undo::REPLACE, offset, std::tstring(lpCharBuffer, *lpNumberOfCharsRead) });
        const DWORD length = (std::min)(DWORD(text.size()), maxchars);
        ScreenReplace(hOutput, lpCharBuffer, lpNumberOfCharsRead, &offset, text.data(), length);
    };

    // The rows the line is on: F7 and F9 put their box above or below them
    auto LineTop = [&]() { return g_lineStart.Y; };
    auto LineBottom = [&]() { return Advance(g_lineStart, GetConsoleColumns(hOutput), lpCharBuffer, 0, *lpNumberOfCharsRead).Y; };

    // Put the history line picked from F7 or F9 (its index, or -1 for none) in place of the line
    auto RecallPicked = [&](const int picked)
    {
        if (picked < 0)
            return;
        g_history_it = g_history.begin() + picked;   // Up and Down carry on from here
        const std::tstring line = *g_history_it;
        SetLine(line, DWORD(line.size()));
    };

    // The line as it is, with part of the last command copied over it from the cursor (F1, F2, F3)
    auto CopyFromLast = [&](DWORD end)
    {
        const std::tstring& last = g_history.front();
        std::tstring text(lpCharBuffer, *lpNumberOfCharsRead);
        if (text.size() < end)
            text.resize(end);
        text.replace(offset, end - offset, last, offset, end - offset);
        SetLine(text, end);
    };

    // End the line, as Enter does. When typed, it is added to the history and its alias expanded:
    // the commands after a $T in the alias come in the next reads.
    auto Finish = [&](const bool typed) -> BOOL
    {
        if (offset < *lpNumberOfCharsRead)
            ScreenMoveCursor(hOutput, lpCharBuffer, &offset, *lpNumberOfCharsRead);

        if (typed)
        {
            if (*lpNumberOfCharsRead > 0)
                AddHistory(std::tstring(lpCharBuffer, *lpNumberOfCharsRead));

            std::vector<std::tstring> rest;
            ExpandAliasLines(lpNumberOfCharsRead, lpCharBuffer, nNumberOfCharsToRead, &rest);
            for (auto it = rest.rbegin(); it != rest.rend(); ++it)
                g_pending.push_front({ *it, true, false });
        }

        const TCHAR text[] = TEXT("\r\n");
        StrAppend(lpCharBuffer, lpNumberOfCharsRead, text);
        RadWriteConsole(hOutput, ARRAY_X(text) - 1, nullptr, nullptr);
        SetConsoleCursorInfo(hOutput, &cursor);
        return TRUE;
    };

    // A line still to come from a paste or a $T: shown and given to this read as if typed
    if (!g_pending.empty() && *lpNumberOfCharsRead == 0)
    {
        const PendingLine next = g_pending.front();
        g_pending.pop_front();
        std::tstring text = next.text;
        if (text.size() > maxchars)
            text.resize(maxchars);
        if (!text.empty())
            ScreenInsert(hOutput, lpCharBuffer, lpNumberOfCharsRead, &offset, text.c_str());
        highlighter.Update(lpCharBuffer, *lpNumberOfCharsRead, offset);
        if (next.complete)
            return Finish(next.typed);
    }

    // The first half of a surrogate pair typed, waiting for the second
    TCHAR highSurrogate = TEXT('\0');

    INPUT_RECORD ir = {};
    DWORD read = 0;
    while (ReadConsoleInput(hConsoleInput, &ir, 1, &read))
    {
        // A change to the line other than an undo or redo leaves nothing to redo
        const std::tstring lineBefore(lpCharBuffer, *lpNumberOfCharsRead);
        bool undoing = false;

        _ASSERTE(*lpNumberOfCharsRead >= offset);
        _ASSERTE(*lpNumberOfCharsRead <= nNumberOfCharsToRead);
        switch (ir.EventType)
        {
        case KEY_EVENT:
        {
            MapReadlineKey(ir.Event.KeyEvent, pInputControl != nullptr ? pInputControl->dwCtrlWakeupMask : 0);
            switch (ir.Event.KeyEvent.wVirtualKeyCode)
            {
            case VK_SHIFT:
            case VK_CONTROL:
            case VK_MENU:
                break;

            case VK_LEFT:
                if (ir.Event.KeyEvent.bKeyDown && offset > 0)
                {
                    if (ir.Event.KeyEvent.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED))
                    {
                        const DWORD newoffset = StrFindPrev(lpCharBuffer, lpNumberOfCharsRead, offset, wordbreak);
                        ScreenMoveCursor(hOutput, lpCharBuffer, &offset, newoffset);
                    }
                    else
                    {
                        ScreenMoveCursor(hOutput, lpCharBuffer, &offset, PrevCharOffset(lpCharBuffer, offset));
                    }
                }
                break;

            case VK_RIGHT:
                if (ir.Event.KeyEvent.bKeyDown && offset < *lpNumberOfCharsRead)
                {
                    if (ir.Event.KeyEvent.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED))
                    {
                        const DWORD newoffset = StrFindNext(lpCharBuffer, lpNumberOfCharsRead, offset, wordbreak);
                        ScreenMoveCursor(hOutput, lpCharBuffer, &offset, newoffset);
                    }
                    else
                    {
                        ScreenMoveCursor(hOutput, lpCharBuffer, &offset, NextCharOffset(lpCharBuffer, *lpNumberOfCharsRead, offset));
                    }
                }
                break;

            case VK_UP:
            case VK_F5:
                if (ir.Event.KeyEvent.bKeyDown
                    && (g_history_it == g_history.end() || std::next(g_history_it) != g_history.end())
                    && ((ir.Event.KeyEvent.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) == 0))
                {
                    if (g_history_it == g_history.end())
                        g_history_it = g_history.begin();
                    else
                        ++g_history_it;
                    if (g_history_it != g_history.end())
                        Recall(*g_history_it);
                }
                break;

            case VK_DOWN:
                if (ir.Event.KeyEvent.bKeyDown
                    && g_history_it != g_history.end() && g_history_it != g_history.begin()
                    && ((ir.Event.KeyEvent.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) == 0))
                {
                    --g_history_it;
                    Recall(*g_history_it);
                }
                break;

            case VK_PRIOR:  // Page Up: the oldest command
                if (ir.Event.KeyEvent.bKeyDown && !g_history.empty())
                {
                    g_history_it = std::prev(g_history.end());
                    Recall(*g_history_it);
                }
                break;

            case VK_NEXT:   // Page Down: the newest command
                if (ir.Event.KeyEvent.bKeyDown && !g_history.empty())
                {
                    g_history_it = g_history.begin();
                    Recall(*g_history_it);
                }
                break;

            case VK_HOME:
                if (ir.Event.KeyEvent.bKeyDown && offset > 0)
                {
                    if (ir.Event.KeyEvent.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED))
                    {
                        // Ctrl+Home: delete to the start of the line
                        undo.push_back({ Undo::ERASE_BACKWARD, offset, std::tstring(lpCharBuffer, offset) });
                        ScreenEraseBack(hOutput, lpCharBuffer, lpNumberOfCharsRead, &offset, offset);
                    }
                    else
                        ScreenMoveCursor(hOutput, lpCharBuffer, &offset, 0);
                }
                break;

            case VK_END:
                if (ir.Event.KeyEvent.bKeyDown && offset < *lpNumberOfCharsRead)
                {
                    if (ir.Event.KeyEvent.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED))
                    {
                        // Ctrl+End: delete to the end of the line
                        undo.push_back({ Undo::ERASE_FORWARD, offset, std::tstring(lpCharBuffer + offset, *lpNumberOfCharsRead - offset) });
                        ScreenEraseForward(hOutput, lpCharBuffer, lpNumberOfCharsRead, offset, *lpNumberOfCharsRead - offset);
                    }
                    else
                        ScreenMoveCursor(hOutput, lpCharBuffer, &offset, *lpNumberOfCharsRead);
                }
                break;

            case VK_F1:     // Copy one character from the last command
                if (ir.Event.KeyEvent.bKeyDown && !g_history.empty() && offset < g_history.front().size() && offset < maxchars)
                    CopyFromLast(NextCharOffset(g_history.front().c_str(), DWORD(g_history.front().size()), offset));
                break;

            case VK_F2:     // Copy the last command up to the next character typed
                if (ir.Event.KeyEvent.bKeyDown && !g_history.empty() && offset < g_history.front().size())
                {
                    const TCHAR ch = ReadKeyChar(hConsoleInput);
                    const size_t found = ch != TEXT('\0') ? g_history.front().find(ch, offset + 1) : std::tstring::npos;
                    if (found != std::tstring::npos)
                        CopyFromLast(DWORD(found));
                }
                break;

            case VK_F3:     // Copy the rest of the last command
                if (ir.Event.KeyEvent.bKeyDown && !g_history.empty() && offset < g_history.front().size())
                    CopyFromLast(DWORD(g_history.front().size()));
                break;

            case VK_F4:     // Delete up to the next character typed
                if (ir.Event.KeyEvent.bKeyDown && offset < *lpNumberOfCharsRead)
                {
                    const TCHAR ch = ReadKeyChar(hConsoleInput);
                    const DWORD found = ch != TEXT('\0') ? StrFind(lpCharBuffer, lpNumberOfCharsRead, offset + 1, ch) : offset;
                    if (found > offset && found < *lpNumberOfCharsRead)
                    {
                        undo.push_back({ Undo::ERASE_FORWARD, offset, std::tstring(lpCharBuffer + offset, found - offset) });
                        ScreenEraseForward(hOutput, lpCharBuffer, lpNumberOfCharsRead, offset, found - offset);
                    }
                }
                break;

            case VK_F6:     // Ctrl+Z, end of file
                if (ir.Event.KeyEvent.bKeyDown && *lpNumberOfCharsRead < maxchars)
                {
                    const TCHAR buffer[] = { TEXT('\x1A'), TEXT('\0') };
                    undo.push_back({ Undo::INSERT, offset, buffer });
                    ScreenInsert(hOutput, lpCharBuffer, lpNumberOfCharsRead, &offset, buffer);
                }
                break;

            case VK_F8:     // The next older command that starts with the text before the cursor
                if (ir.Event.KeyEvent.bKeyDown && !g_history.empty())
                {
                    const DWORD prefix = offset;
                    auto start = g_history_it == g_history.end() ? g_history.begin() : std::next(g_history_it);
                    auto found = std::find_if(start, g_history.end(), [&](const std::tstring& s) { return StartsWithI(s, lpCharBuffer, prefix); });
                    if (found == g_history.end())   // Wrap around
                    {
                        found = std::find_if(g_history.begin(), start, [&](const std::tstring& s) { return StartsWithI(s, lpCharBuffer, prefix); });
                        if (found == start)
                            found = g_history.end();    // No match
                    }
                    if (found != g_history.end())
                    {
                        g_history_it = found;
                        SetLine(*found, prefix);
                    }
                }
                break;

            case VK_INSERT:
                if (ir.Event.KeyEvent.bKeyDown)
                {
                    mode_input ^= ENABLE_INSERT_MODE; // Does it need to set the handle mode
                    CONSOLE_CURSOR_INFO local = cursor;
                    if ((mode_input & ENABLE_INSERT_MODE) == 0)
                        local.dwSize = 50;
                    SetConsoleCursorInfo(hOutput, &local);
                }
                break;

            case VK_ESCAPE:
                if (ir.Event.KeyEvent.bKeyDown && *lpNumberOfCharsRead > 0)
                {
                    undo.push_back({ Undo::REPLACE, offset, std::tstring(lpCharBuffer, *lpNumberOfCharsRead) });
                    ScreenReplace(hOutput, lpCharBuffer, lpNumberOfCharsRead, &offset, TEXT(""), 0);
                }
                break;

            case VK_BACK:
                if (ir.Event.KeyEvent.bKeyDown && offset > 0)
                {
                    if (ir.Event.KeyEvent.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED))
                    {
                        const DWORD newoffset = StrFindPrev(lpCharBuffer, lpNumberOfCharsRead, offset, wordbreak);
                        const DWORD length = offset - newoffset;
                        undo.push_back({ Undo::ERASE_BACKWARD, offset, std::tstring(lpCharBuffer + offset - length, length) });
                        ScreenEraseBack(hOutput, lpCharBuffer, lpNumberOfCharsRead, &offset, length);
                    }
                    else
                    {
                        const DWORD length = offset - PrevCharOffset(lpCharBuffer, offset);   // A surrogate pair together
                        undo.push_back({ Undo::ERASE_BACKWARD, offset, std::tstring(lpCharBuffer + offset - length, length) });
                        ScreenEraseBack(hOutput, lpCharBuffer, lpNumberOfCharsRead, &offset, length);
                    }
                }
                break;

            case VK_DELETE:
                if (ir.Event.KeyEvent.bKeyDown && offset < *lpNumberOfCharsRead)
                {
                    if (ir.Event.KeyEvent.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED))
                    {
                        const DWORD newoffset = StrFindNext(lpCharBuffer, lpNumberOfCharsRead, offset, wordbreak);
                        const DWORD length = newoffset - offset;
                        undo.push_back({ Undo::ERASE_FORWARD, offset, std::tstring(lpCharBuffer + offset, length) });
                        ScreenEraseForward(hOutput, lpCharBuffer, lpNumberOfCharsRead, offset, newoffset - offset);
                    }
                    else
                    {
                        const DWORD length = NextCharOffset(lpCharBuffer, *lpNumberOfCharsRead, offset) - offset;   // A surrogate pair together
                        undo.push_back({ Undo::ERASE_FORWARD, offset, std::tstring(lpCharBuffer + offset, length) });
                        ScreenEraseForward(hOutput, lpCharBuffer, lpNumberOfCharsRead, offset, length);
                    }
                }
                break;

            case VK_F7:
                if (ir.Event.KeyEvent.bKeyDown && (ir.Event.KeyEvent.dwControlKeyState & (LEFT_ALT_PRESSED | RIGHT_ALT_PRESSED)) != 0)
                {
                    // Alt+F7: clear the history
                    {
                        const std::lock_guard<std::mutex> lock(g_historyMutex);
                        g_history.clear();
                    }
                    g_history_it = g_history.end();
                }
                else if (ir.Event.KeyEvent.bKeyDown && ((ir.Event.KeyEvent.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) == 0))
                {
                    TCHAR command[1024] = TEXT("");

                    if (GetEnvironmentVariable(TEXT("RAD_HISTORY_PIPE"), command, ARRAYSIZE(command)))
                    {
                        // The current line goes to the program in RAD_LINE as it is, and in place of %RAD_LINE% (or any other variable)
                        // in its command, escaped to stay inside the quotes around it
                        const std::tstring line(lpCharBuffer, *lpNumberOfCharsRead);
                        SetEnvironmentVariableScoped rad_line(TEXT("RAD_LINE"), EscapeForQuotes(line).c_str());
                        std::vector<TCHAR> expanded(ExpandEnvironmentStrings(command, nullptr, 0) + 1);
                        if (ExpandEnvironmentStrings(command, expanded.data(), (DWORD) expanded.size()) == 0)
                            expanded.assign(command, command + lstrlen(command) + 1);
                        SetEnvironmentVariable(TEXT("RAD_LINE"), line.c_str());

                        const COORD pos = GetConsoleCursorPosition(hOutput);
                        const TCHAR text[] = TEXT("\r\n");
                        RadWriteConsole(hOutput, ARRAY_X(text) - 1, nullptr, nullptr);

                        std::unique_ptr<HANDLE, HANDLE_Deleter> hInputWritePipe;
                        std::unique_ptr<HANDLE, HANDLE_Deleter> hOutputReadPipe;
                        PROCESS_INFORMATION pi = {};
                        // The program gets the input mode as it was (Ctrl+C a signal), until the end of this block
                        SaveConsoleMode mode_while_picking(hConsoleInput);
                        SetConsoleMode(hConsoleInput, save_mode_input.mode());
                        if (!CreateProcess(expanded.data(), &pi, &hInputWritePipe, &hOutputReadPipe))
                        {
                            COORD resetpos = GetConsoleCursorPosition(hOutput);
                            --resetpos.Y;
                            resetpos.X = pos.X;
                            SetConsoleCursorPosition(hOutput, resetpos);
                            g_lineStart = FindLineStart(hOutput, lpCharBuffer, offset);   // The program may have scrolled the screen
                            break;
                        }

                        std::unique_ptr<HANDLE, HANDLE_Deleter> hThread(pi.hThread);
                        std::unique_ptr<HANDLE, HANDLE_Deleter> hProcess(pi.hProcess);

                        if (!WriteHistoryANSI(hInputWritePipe.get()))
                            break;
                        hInputWritePipe.reset();

                        WaitForSingleObject(hProcess.get(), INFINITE);

                        {
                            COORD resetpos = GetConsoleCursorPosition(hOutput);
                            --resetpos.Y;
                            resetpos.X = pos.X;
                            SetConsoleCursorPosition(hOutput, resetpos);
                            g_lineStart = FindLineStart(hOutput, lpCharBuffer, offset);   // The program may have scrolled the screen
                        }

                        TCHAR buffer[1024];
                        DWORD chars = 0;

                        if (!ReadFileANSI(hOutputReadPipe.get(), buffer, ARRAYSIZE(buffer), &chars))
                            break;
                        hOutputReadPipe.reset();
                        // Drop the trailing newline: there may be none (nothing picked, or too long to convert)
                        while (chars > 0 && (buffer[chars - 1] == TEXT('\n') || buffer[chars - 1] == TEXT('\r')))
                            --chars;
                        buffer[chars] = TEXT('\0');

                        if (chars > 0)
                            SetLine(std::tstring(buffer, chars), chars);
                    }
                    else
                        RecallPicked(HistoryPopup(hConsoleInput, hOutput, LineTop(), LineBottom()));
                }
                break;

            case VK_F9:     // Recall a command by its number, as F7 lists them
                if (ir.Event.KeyEvent.bKeyDown)
                    RecallPicked(HistoryNumberPopup(hConsoleInput, hOutput, LineTop(), LineBottom()));
                break;

            case VK_RETURN:
                if (ir.Event.KeyEvent.bKeyDown && ((ir.Event.KeyEvent.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) == 0))
                    return Finish(true);
                break;

            default:
                if (ir.Event.KeyEvent.bKeyDown)
                {
                    if (ctrlc && ir.Event.KeyEvent.uChar.tChar == 3)
                    {
                        // Ctrl+C: drop the line, and any lines still to come from a paste, as the console's own editor does
                        g_pending.clear();
                        if (offset < *lpNumberOfCharsRead)
                            ScreenMoveCursor(hOutput, lpCharBuffer, &offset, *lpNumberOfCharsRead);
                        RadWriteConsole(hOutput, TEXT("^C"), 2, nullptr, nullptr);
                        *lpNumberOfCharsRead = 0;
                        offset = 0;
                        Finish(false);
                        // And signal it, as the key does when it isn't read as a key: in a batch file cmd then asks
                        // "Terminate batch job (Y/N)?"
                        GenerateConsoleCtrlEvent(CTRL_C_EVENT, 0);
                        return TRUE;
                    }
                    else if (pInputControl != nullptr
                        && ir.Event.KeyEvent.uChar.tChar < (8 * sizeof(pInputControl->dwCtrlWakeupMask))
                        && (pInputControl->dwCtrlWakeupMask & (1 << ir.Event.KeyEvent.uChar.tChar)))
                    {
                        // BUG in original ConsoleInput doesn't properly insert the character
                        StrAppend(lpCharBuffer, lpNumberOfCharsRead, TEXT(" "));
                        lpCharBuffer[offset] = ir.Event.KeyEvent.uChar.tChar;
                        return TRUE;
                    }
                    else if (ir.Event.KeyEvent.wVirtualKeyCode == TEXT('V') && ((ir.Event.KeyEvent.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) != 0))
                    {
                        const HWND hWnd = ::GetConsoleWindow();
                        int retry = 10;
                        while (retry && !OpenClipboard(hWnd))
                            --retry;
                        if (retry <= 0)
                            break;

                        // Copied out: the clipboard's own memory must not be changed
                        std::wstring clip;
                        const HANDLE hData = GetClipboardData(CF_UNICODETEXT);
                        const wchar_t* pClipData = hData ? (const wchar_t*) GlobalLock(hData) : nullptr;
                        if (pClipData)
                        {
                            clip = pClipData;
                            GlobalUnlock(hData);
                        }
                        CloseClipboard();

                        // Line breaks at the end are dropped, so the last line is left to edit rather than run.
                        // Each line before it is a command, as if typed and Enter pressed: the first is ended here,
                        // the others come in the next reads.
                        while (!clip.empty() && (clip.back() == L'\r' || clip.back() == L'\n'))
                            clip.pop_back();
                        std::vector<std::wstring> lines(1);
                        for (size_t k = 0; k < clip.size(); ++k)
                        {
                            if (clip[k] == L'\r' || clip[k] == L'\n')
                            {
                                if (clip[k] == L'\r' && k + 1 < clip.size() && clip[k + 1] == L'\n')
                                    ++k;
                                lines.emplace_back();
                            }
                            else
                                lines.back() += clip[k];
                        }

                        // Only as much as fits in the buffer
                        std::wstring& first = lines.front();
                        const DWORD room = maxchars > *lpNumberOfCharsRead ? maxchars - *lpNumberOfCharsRead : 0;
                        if (first.size() > room)
                            first.resize(room);

                        if (!first.empty())
                        {
                            // TODO if (mode_input & ENABLE_INSERT_MODE)
                            undo.push_back({ Undo::INSERT, offset, first });
                            ScreenInsert(hOutput, lpCharBuffer, lpNumberOfCharsRead, &offset, first.c_str());
                        }

                        if (lines.size() > 1)
                        {
                            for (size_t k = 1; k < lines.size(); ++k)
                                g_pending.push_back({ lines[k], k + 1 < lines.size(), true });
                            highlighter.Update(lpCharBuffer, *lpNumberOfCharsRead, offset);
                            return Finish(true);
                        }
                    }
                    else if (ir.Event.KeyEvent.wVirtualKeyCode == TEXT('Z') && ((ir.Event.KeyEvent.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) != 0))
                    {
                        if (!undo.empty())
                        {
                            const Undo before = { Undo::REPLACE, offset, std::tstring(lpCharBuffer, *lpNumberOfCharsRead) };
                            const Undo& u = undo.back();
                            switch (u.type)
                            {
                            case Undo::INSERT:
                                ScreenMoveCursor(hOutput, lpCharBuffer, &offset, u.offset);
                                ScreenEraseForward(hOutput, lpCharBuffer, lpNumberOfCharsRead, offset, (DWORD) u.data.length());
                                break;

                            case Undo::ERASE_FORWARD:
                                ScreenMoveCursor(hOutput, lpCharBuffer, &offset, u.offset);
                                ScreenInsert(hOutput, lpCharBuffer, lpNumberOfCharsRead, &offset, u.data.c_str());
                                ScreenMoveCursor(hOutput, lpCharBuffer, &offset, offset - ((DWORD) u.data.length()));
                                break;

                            case Undo::ERASE_BACKWARD:
                                ScreenInsert(hOutput, lpCharBuffer, lpNumberOfCharsRead, &offset, u.data.c_str());
                                break;

                            case Undo::REPLACE:
                                ScreenReplace(hOutput, lpCharBuffer, lpNumberOfCharsRead, &offset, u.data.c_str(), (DWORD) u.data.length());
                                ScreenMoveCursor(hOutput, lpCharBuffer, &offset, u.offset);
                                break;

                            default:
                                _ASSERT_EXPR(FALSE, TEXT("Unknown undo type"));
                                break;
                            }
                            undo.pop_back();
                            redo.push_back(before);
                            undoing = true;
                        }
                    }
                    else if (ir.Event.KeyEvent.wVirtualKeyCode == TEXT('Y') && ((ir.Event.KeyEvent.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) != 0))
                    {
                        // Redo: back to the line as it was before the last undo
                        if (!redo.empty())
                        {
                            const Undo r = redo.back();
                            redo.pop_back();
                            undo.push_back({ Undo::REPLACE, offset, std::tstring(lpCharBuffer, *lpNumberOfCharsRead) });
                            ScreenReplace(hOutput, lpCharBuffer, lpNumberOfCharsRead, &offset, r.data.c_str(), DWORD(r.data.size()));
                            ScreenMoveCursor(hOutput, lpCharBuffer, &offset, r.offset);
                            undoing = true;
                        }
                    }
                    else if (ir.Event.KeyEvent.uChar.tChar != TEXT('\0'))
                    {
                        const TCHAR ch = ir.Event.KeyEvent.uChar.tChar;
                        TCHAR typed[3] = { ch, TEXT('\0'), TEXT('\0') };
#ifdef UNICODE
                        // A character outside the BMP (eg an emoji) comes as two keys, a surrogate each: they go in together
                        if (IS_HIGH_SURROGATE(ch))
                        {
                            highSurrogate = ch;
                            break;
                        }
                        if (IS_LOW_SURROGATE(ch) && highSurrogate != TEXT('\0'))
                        {
                            typed[0] = highSurrogate;
                            typed[1] = ch;
                        }
                        highSurrogate = TEXT('\0');
#endif
                        const DWORD length = DWORD(_tcslen(typed));

                        if ((mode_input & ENABLE_INSERT_MODE) || offset >= *lpNumberOfCharsRead)
                        {
                            if (*lpNumberOfCharsRead + length > maxchars)
                                break;  // The buffer is full
                            undo.push_back({ Undo::INSERT, offset, typed });
                            ScreenInsert(hOutput, lpCharBuffer, lpNumberOfCharsRead, &offset, typed);
                        }
                        else
                        {
                            // Overwrite the character at the cursor (both halves of a surrogate pair)
                            const DWORD next = NextCharOffset(lpCharBuffer, *lpNumberOfCharsRead, offset);
                            if (*lpNumberOfCharsRead - (next - offset) + length > maxchars)
                                break;  // The buffer is full
                            const DWORD oldWidth = GetPrintWidth(lpCharBuffer, offset, next);
                            const DWORD newWidth = GetPrintWidth(typed, 0, length);
                            undo.push_back({ Undo::REPLACE, offset, std::tstring(lpCharBuffer, *lpNumberOfCharsRead) });
                            if (oldWidth == 1 && newWidth == 1)
                            {
                                // Just write over it (a wide character could move to the next row)
                                StrErase(lpCharBuffer, lpNumberOfCharsRead, offset, next - offset);
                                StrInsert(lpCharBuffer, lpNumberOfCharsRead, offset, typed);
                                RadWriteConsole(hOutput, typed, length, nullptr, nullptr);
                                offset += length;
                            }
                            else
                            {
                                // The rest of the line moves
                                std::tstring text(lpCharBuffer, *lpNumberOfCharsRead);
                                text.replace(offset, next - offset, typed);
                                const DWORD newoffset = offset + length;
                                ScreenReplace(hOutput, lpCharBuffer, lpNumberOfCharsRead, &offset, text.c_str(), DWORD(text.size()));
                                ScreenMoveCursor(hOutput, lpCharBuffer, &offset, newoffset);
                            }
                        }
                    }
                }
                break;
            }

            break;
        }
        }

        if (!undoing && !redo.empty() && lineBefore.compare(0, lineBefore.size(), lpCharBuffer, *lpNumberOfCharsRead) != 0)
            redo.clear();

        // After every edit (only redrawn when the text changed)
        highlighter.Update(lpCharBuffer, *lpNumberOfCharsRead, offset);
    }

    return TRUE;
}

void RadSetHighlight(_In_opt_ RadHighlightFunc highlight)
{
    g_highlight = highlight;
}

// From a copy: RadLine calls this on its pipe thread, and writing to a slow client mustn't hold up the console
BOOL WriteHistory(_In_ HANDLE hOutput)
{
    const std::deque<std::tstring> history = CopyHistory();
    for (auto it = history.rbegin(); it != history.rend(); ++it)
    {
        const auto& s = *it;
        const DWORD cbBytesToWrite = DWORD(s.length() * sizeof(TCHAR));
        DWORD cbBytesWritten;
        BOOL fSuccess = WriteFile(hOutput, s.data(), cbBytesToWrite, &cbBytesWritten, nullptr);
        if (!fSuccess || cbBytesToWrite != cbBytesWritten)
            return FALSE;

        fSuccess = WriteFile(hOutput, TEXT("\n"), sizeof(TCHAR), &cbBytesWritten, nullptr);
        if (!fSuccess || sizeof(TCHAR) != cbBytesWritten)
            return FALSE;
    }
    return TRUE;
}

BOOL WriteHistoryANSI(_In_ HANDLE hOutput)
{
    const std::deque<std::tstring> history = CopyHistory();
    for (auto it = history.rbegin(); it != history.rend(); ++it)
    {
        const auto& s = *it;
        BOOL fSuccess = WriteFileANSI(hOutput, s.data(), static_cast<int>(s.length()));
        if (!fSuccess)
            return FALSE;

        fSuccess = WriteFileANSI(hOutput, TEXT("\n"), 1);
        if (!fSuccess)
            return FALSE;
    }
    return TRUE;
}

}
