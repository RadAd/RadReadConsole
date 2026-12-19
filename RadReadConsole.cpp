#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <tchar.h>
#include <crtdbg.h>
#include <shlwapi.h>
#include <stdio.h>

#include <string>
#include <deque>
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

// Add a line to the history: a repeat of the last command isn't added twice
void AddHistory(const std::tstring& line)
{
    if (!g_history.empty() && g_history.front() == line)
        return;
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
            return ir.Event.KeyEvent.uChar.tChar;
        }
    }
    return TEXT('\0');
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

inline bool IsDoubleWidth(const TCHAR ch)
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

inline DWORD GetPrintWidth(LPCTSTR lpStr, const DWORD begin, const DWORD end)
{
    _ASSERTE(begin <= end);
    DWORD w = 0;
    for (DWORD i = begin; i < end; ++i)
        w += IsDoubleWidth(lpStr[i]) ? 2 : 1;
    return w;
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

inline SHORT ScreenMoveCursor(HANDLE hOutput, LPCTSTR lpCharBuffer, LPDWORD poffset, const DWORD newoffset)
{
    const SHORT diff = newoffset < *poffset
        ? -SHORT(GetPrintWidth(lpCharBuffer, newoffset, *poffset))
        : SHORT(GetPrintWidth(lpCharBuffer, *poffset, newoffset));
    const COORD pos = Move(hOutput, GetConsoleCursorPosition(hOutput), diff);
    SetConsoleCursorPosition(hOutput, pos);
    *poffset = newoffset;
    return diff;
}

inline void ScreenEraseBack(HANDLE hOutput, LPTSTR lpCharBuffer, LPDWORD lpNumberOfCharsRead, LPDWORD poffset, const DWORD length)
{
    _ASSERTE(*poffset <= *lpNumberOfCharsRead);
    _ASSERTE(length <= *poffset);
    const DWORD newoffset = *poffset - length;
    const SHORT diff = ScreenMoveCursor(hOutput, lpCharBuffer, poffset, newoffset);
    StrErase(lpCharBuffer, lpNumberOfCharsRead, newoffset, length);
    const COORD pos = GetConsoleCursorPosition(hOutput);
    DWORD written = 0;
    RadWriteConsoleOutputCharacter(hOutput, lpCharBuffer + newoffset, *lpNumberOfCharsRead - newoffset, pos, &written);
    FillConsoleOutputCharacter(hOutput, TEXT(' '), -diff, Move(hOutput, pos, SHORT(written)), &written);
    _ASSERTE(*poffset <= *lpNumberOfCharsRead);
}

inline void ScreenEraseForward(HANDLE hOutput, LPTSTR lpCharBuffer, LPDWORD lpNumberOfCharsRead, const DWORD offset, const DWORD length)
{
    _ASSERTE(offset <= *lpNumberOfCharsRead);
    _ASSERTE(length <= (*lpNumberOfCharsRead  - offset));
    const DWORD newoffset = offset + length;
    const DWORD width = GetPrintWidth(lpCharBuffer, offset, newoffset);
    StrErase(lpCharBuffer, lpNumberOfCharsRead, offset, length);
    const COORD pos = GetConsoleCursorPosition(hOutput);
    DWORD written = 0;
    RadWriteConsoleOutputCharacter(hOutput, lpCharBuffer + offset, *lpNumberOfCharsRead - offset, pos, &written);
    FillConsoleOutputCharacter(hOutput, TEXT(' '), width, Move(hOutput, pos, SHORT(written)), &written);
    _ASSERTE(offset <= *lpNumberOfCharsRead);
}

inline void ScreenReplace(HANDLE hOutput, LPTSTR lpCharBuffer, LPDWORD lpNumberOfCharsRead, LPDWORD poffset, LPCTSTR lpText, const DWORD length)
{
    _ASSERTE(*poffset <= *lpNumberOfCharsRead);
    const SHORT diff = SHORT(GetPrintWidth(lpCharBuffer, 0, *lpNumberOfCharsRead)) - SHORT(GetPrintWidth(lpText, 0, length));
    ScreenMoveCursor(hOutput, lpCharBuffer, poffset, 0);
    StrCopy(lpCharBuffer, lpNumberOfCharsRead, lpText, length);
    RadWriteConsole(hOutput, lpCharBuffer, *lpNumberOfCharsRead, nullptr, nullptr);
    if (diff > 0)
    {
        DWORD written = 0;
        FillConsoleOutputCharacter(hOutput, TEXT(' '), diff, GetConsoleCursorPosition(hOutput), &written);
    }
    *poffset = *lpNumberOfCharsRead;
    _ASSERTE(*poffset <= *lpNumberOfCharsRead);
}

inline void ScreenInsert(HANDLE hOutput, LPTSTR lpCharBuffer, LPDWORD lpNumberOfCharsRead, LPDWORD poffset, LPCTSTR lpText)
{
    _ASSERTE(*poffset <= *lpNumberOfCharsRead);
    const DWORD length = StrInsert(lpCharBuffer, lpNumberOfCharsRead, *poffset, lpText);
    RadWriteConsole(hOutput, lpText, length, nullptr, nullptr);
    *poffset += length;

    COORD pos = GetConsoleCursorPosition(hOutput);
    RadWriteConsole(hOutput, BUFFER_X(lpCharBuffer, lpNumberOfCharsRead, *poffset), nullptr, nullptr);
    pos.Y -= CalcScroll(hOutput, pos, (SHORT) (*lpNumberOfCharsRead - *poffset));
    SetConsoleCursorPosition(hOutput, pos);
    _ASSERTE(*poffset <= *lpNumberOfCharsRead);
}

// F7 without RAD_HISTORY_PIPE: a list of the history in a box over the screen, as the console's own editor shows.
// Oldest at the top, starting on the newest. Up, Down, Page Up, Page Down, Home and End move, Enter picks, Esc cancels.
// lineTop and lineBottom are the rows the line being edited is on: the box goes above or below them, where there is more room.
// Returns the index in g_history of the line picked, or -1.
int HistoryPopup(HANDLE hInput, HANDLE hOutput, SHORT lineTop, SHORT lineBottom)
{
    const int count = int(g_history.size());
    if (count == 0)
        return -1;

    CONSOLE_SCREEN_BUFFER_INFO bi = {};
    if (!GetConsoleScreenBufferInfo(hOutput, &bi))
        return -1;
    const SMALL_RECT& win = bi.srWindow;

    const int above = lineTop - win.Top;
    const int below = win.Bottom - lineBottom;
    const int space = (std::max)(above, below);
    const int rows = (std::min)({ count, space - 2, 20 });   // Rows of history shown, inside the border
    const int winWidth = win.Right - win.Left + 1;
    if (rows < 1 || winWidth < 12)
        return -1;

#ifdef UNICODE
    const TCHAR chH = L'\x2500', chV = L'\x2502', chTL = L'\x250C', chTR = L'\x2510', chBL = L'\x2514', chBR = L'\x2518', chMore = L'\x2026';
#else
    const TCHAR chH = '-', chV = '|', chTL = '+', chTR = '+', chBL = '+', chBR = '+', chMore = '>';
#endif

    // Each line numbered from 0, oldest first
    const int digits = int(std::to_string(count - 1).size());
    size_t longest = 0;
    for (const std::tstring& s : g_history)
        longest = (std::max)(longest, s.size());
    const int inner = int((std::min)(size_t(winWidth - 2), digits + 2 + (std::max)(longest, size_t(8))));
    const SHORT width = SHORT(inner + 2);
    const SHORT height = SHORT(rows + 2);
    SMALL_RECT rc;
    rc.Left = win.Left;
    rc.Right = SHORT(win.Left + width - 1);
    rc.Top = below >= above ? SHORT(lineBottom + 1) : SHORT(lineTop - height);
    rc.Bottom = SHORT(rc.Top + height - 1);

    // What the box covers, to put back
    const COORD size = { width, height };
    const COORD origin = { 0, 0 };
    std::vector<CHAR_INFO> saved(size_t(width) * height);
    SMALL_RECT rcRead = rc;
    if (!ReadConsoleOutput(hOutput, saved.data(), size, origin, &rcRead))
        return -1;

    CONSOLE_CURSOR_INFO cursor = {};
    GetConsoleCursorInfo(hOutput, &cursor);
    CONSOLE_CURSOR_INFO hidden = cursor;
    hidden.bVisible = FALSE;
    SetConsoleCursorInfo(hOutput, &hidden);

    const WORD normal = bi.wAttributes;
    const WORD selected = WORD((normal & 0xFF00) | ((normal & 0x0F) << 4) | ((normal & 0xF0) >> 4));
    const LPCTSTR title = TEXT(" History ");

    int sel = count - 1;
    int top = (std::max)(0, count - rows);
    int result = -1;

    std::vector<CHAR_INFO> box(saved.size());
    for (bool done = false; !done; )
    {
        // Draw
        auto put = [&](int x, int y, TCHAR c, WORD a) { CHAR_INFO& ci = box[size_t(y) * width + x]; ci.Char.tChar = c; ci.Attributes = a; };
        for (int x = 0; x < width; ++x)
        {
            put(x, 0, chH, normal);
            put(x, height - 1, chH, normal);
        }
        put(0, 0, chTL, normal);
        put(width - 1, 0, chTR, normal);
        put(0, height - 1, chBL, normal);
        put(width - 1, height - 1, chBR, normal);
        for (int i = 0; title[i] != TEXT('\0') && i + 2 < width - 1; ++i)
            put(i + 2, 0, title[i], normal);
        for (int r = 0; r < rows; ++r)
        {
            const int i = top + r;
            const WORD a = i == sel ? selected : normal;
            put(0, r + 1, chV, normal);
            put(width - 1, r + 1, chV, normal);

            TCHAR number[16];
            _stprintf_s(number, TEXT("%*d: "), digits, i);
            std::tstring text = number;
            text += g_history[size_t(count - 1 - i)];
            for (TCHAR& c : text)
                if (c < TEXT(' '))
                    c = TEXT('?');
            if (int(text.size()) > inner)
            {
                text.resize(size_t(inner));
                text.back() = chMore;
            }
            text.resize(size_t(inner), TEXT(' '));
            for (int x = 0; x < inner; ++x)
                put(x + 1, r + 1, text[size_t(x)], a);
        }
        SMALL_RECT rcWrite = rc;
        WriteConsoleOutput(hOutput, box.data(), size, origin, &rcWrite);

        // Keys
        INPUT_RECORD ir = {};
        DWORD read = 0;
        if (!ReadConsoleInput(hInput, &ir, 1, &read))
            break;
        if (ir.EventType != KEY_EVENT || !ir.Event.KeyEvent.bKeyDown)
            continue;
        switch (ir.Event.KeyEvent.wVirtualKeyCode)
        {
        case VK_UP:     sel = (std::max)(0, sel - 1); break;
        case VK_DOWN:   sel = (std::min)(count - 1, sel + 1); break;
        case VK_PRIOR:  sel = (std::max)(0, sel - rows); break;
        case VK_NEXT:   sel = (std::min)(count - 1, sel + rows); break;
        case VK_HOME:   sel = 0; break;
        case VK_END:    sel = count - 1; break;
        case VK_RETURN: result = count - 1 - sel; done = true; break;
        case VK_ESCAPE:
        case VK_F7:
            done = true;
            break;
        }
        if (sel < top)
            top = sel;
        else if (sel >= top + rows)
            top = sel - rows + 1;
    }

    SMALL_RECT rcRestore = rc;
    WriteConsoleOutput(hOutput, saved.data(), size, origin, &rcRestore);
    SetConsoleCursorInfo(hOutput, &cursor);
    return result;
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

        // One attribute per cell: a control character is shown as two cells (^A)
        std::vector<WORD> cells;
        cells.reserve(length);
        for (DWORD i = 0; i < length; ++i)
        {
            cells.push_back(attributes[i]);
            if (IsDoubleWidth(lpCharBuffer[i]))
                cells.push_back(attributes[i]);
        }

        const COORD start = Move(m_hOutput, GetConsoleCursorPosition(m_hOutput), -SHORT(GetPrintWidth(lpCharBuffer, 0, offset)));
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
        if (IsDoubleWidth(lpCharBuffer[end]))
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
        if (IsDoubleWidth(lpCharacter[end]))
        {
            if (!WriteConsoleOutputCharacter(hConsoleOutput, lpCharacter + begin, end - begin, dwWriteCoord, &NumberOfCharsWritten)) return FALSE;
            dwWriteCoord = Move(hConsoleOutput, dwWriteCoord, SHORT(NumberOfCharsWritten));
            *lpNumberOfCharsWritten += NumberOfCharsWritten;
            const TCHAR chevron[] = { TEXT('^'), TCHAR(TEXT('A') + lpCharacter[end] - 1) };
            if (!WriteConsoleOutputCharacter(hConsoleOutput, ARRAY_X(chevron), dwWriteCoord, &NumberOfCharsWritten)) return FALSE;
            dwWriteCoord = Move(hConsoleOutput, dwWriteCoord, SHORT(NumberOfCharsWritten));
            *lpNumberOfCharsWritten += NumberOfCharsWritten;
            begin = end + 1;
        }
    if (!WriteConsoleOutputCharacter(hConsoleOutput, lpCharacter + begin, nLength - begin, dwWriteCoord, &NumberOfCharsWritten)) return FALSE;
    //dwWriteCoord = Move(hConsoleOutput, dwWriteCoord, NumberOfCharsWritten);
    *lpNumberOfCharsWritten += NumberOfCharsWritten;
    return TRUE;
}

void ExpandAlias(LPDWORD lpNumberOfCharsRead, LPTSTR lpCharBuffer, DWORD nNumberOfCharsToRead)
{
    if (*lpNumberOfCharsRead <= 0 || lpCharBuffer[0] == TEXT(' '))
        return;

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
                // TODO This is not correct behaviour - it should return here and then on the next call return the rest
                StrErase(lpCharBuffer, lpNumberOfCharsRead, r, 2);
                StrInsert(lpCharBuffer, lpNumberOfCharsRead, r, TEXT('&'));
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
                if (c < args.size())
                    r += StrInsert(lpCharBuffer, lpNumberOfCharsRead, r, args[c].c_str());
            }
            break;

            case TEXT('*'):
                StrErase(lpCharBuffer, lpNumberOfCharsRead, r, 2);
                for (size_t c = 1; c < args.size(); ++c)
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
    }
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

    mode_input |= ENABLE_INSERT_MODE;

    // TODO Original only return max nNumberOfCharsToRead to buffer even though it accepts the whole line before returning. Next call returns the next characters.
    // TODO If nNumberOfCharsToRead is less than 128 seems to use an internal buffer of 128
    // TODO Original seems to use an internal buffer that is not copied to until returning
    // TODO Check for nNumberOfCharsToRead when inserting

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

    if (pInputControl != nullptr)
    {
        _ASSERTE(pInputControl->nLength == sizeof(CONSOLE_READCONSOLE_CONTROL));

        offset = pInputControl->nInitialChars;
        *lpNumberOfCharsRead = offset;

        _ASSERT(pInputControl->dwControlKeyState == 0);
        // TODO pInputControl->dwControlKeyState
    }

    // The line can start with text (ie after completion), colour it before any key
    Highlighter highlighter(hOutput);
    highlighter.Update(lpCharBuffer, *lpNumberOfCharsRead, offset, true);

    //lpCharBuffer[*lpNumberOfCharsRead] = TEXT('\0');
    LPCTSTR wordbreak = TEXT("/\\=[]{}()");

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

    INPUT_RECORD ir = {};
    DWORD read = 0;
    while (ReadConsoleInput(hConsoleInput, &ir, 1, &read))
    {
        _ASSERTE(*lpNumberOfCharsRead >= offset);
        _ASSERTE(*lpNumberOfCharsRead <= nNumberOfCharsToRead);
        switch (ir.EventType)
        {
        case KEY_EVENT:
        {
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
                        ScreenMoveCursor(hOutput, lpCharBuffer, &offset, offset - 1);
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
                        ScreenMoveCursor(hOutput, lpCharBuffer, &offset, offset + 1);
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
                    CopyFromLast(offset + 1);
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
                        undo.push_back({ Undo::ERASE_BACKWARD, offset, std::tstring(lpCharBuffer + offset - 1, 1) });
                        ScreenEraseBack(hOutput, lpCharBuffer, lpNumberOfCharsRead, &offset, 1);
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
                        undo.push_back({ Undo::ERASE_FORWARD, offset, std::tstring(lpCharBuffer + offset, 1) });
                        ScreenEraseForward(hOutput, lpCharBuffer, lpNumberOfCharsRead, offset, 1);
                    }
                }
                break;

            case VK_F7:
                if (ir.Event.KeyEvent.bKeyDown && (ir.Event.KeyEvent.dwControlKeyState & (LEFT_ALT_PRESSED | RIGHT_ALT_PRESSED)) != 0)
                {
                    // Alt+F7: clear the history
                    g_history.clear();
                    g_history_it = g_history.end();
                }
                else if (ir.Event.KeyEvent.bKeyDown && ((ir.Event.KeyEvent.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) == 0))
                {
                    TCHAR command[1024] = TEXT("");

                    if (GetEnvironmentVariable(TEXT("RAD_HISTORY_PIPE"), command, ARRAYSIZE(command)))
                    {
                        const COORD pos = GetConsoleCursorPosition(hOutput);
                        const TCHAR text[] = TEXT("\r\n");
                        RadWriteConsole(hOutput, ARRAY_X(text) - 1, nullptr, nullptr);

                        std::unique_ptr<HANDLE, HANDLE_Deleter> hInputWritePipe;
                        std::unique_ptr<HANDLE, HANDLE_Deleter> hOutputReadPipe;
                        PROCESS_INFORMATION pi = {};
                        if (!CreateProcess(command, &pi, &hInputWritePipe, &hOutputReadPipe))
                        {
                            COORD resetpos = GetConsoleCursorPosition(hOutput);
                            --resetpos.Y;
                            resetpos.X = pos.X;
                            SetConsoleCursorPosition(hOutput, resetpos);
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
                    {
                        // The rows the line is on, the list goes above or below them
                        const COORD pos = GetConsoleCursorPosition(hOutput);
                        const COORD start = Move(hOutput, pos, -SHORT(GetPrintWidth(lpCharBuffer, 0, offset)));
                        const COORD end = Move(hOutput, pos, SHORT(GetPrintWidth(lpCharBuffer, offset, *lpNumberOfCharsRead)));
                        const int picked = HistoryPopup(hConsoleInput, hOutput, start.Y, end.Y);
                        if (picked >= 0)
                        {
                            g_history_it = g_history.begin() + picked;   // Up and Down carry on from here
                            const std::tstring line = *g_history_it;
                            SetLine(line, DWORD(line.size()));
                        }
                    }
                }
                break;

            case VK_RETURN:
                if (ir.Event.KeyEvent.bKeyDown && ((ir.Event.KeyEvent.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) == 0))
                {
                    if (offset < *lpNumberOfCharsRead)
                        ScreenMoveCursor(hOutput, lpCharBuffer, &offset, *lpNumberOfCharsRead);

                    if (*lpNumberOfCharsRead > 0)
                        AddHistory(std::tstring(lpCharBuffer, *lpNumberOfCharsRead));

                    ExpandAlias(lpNumberOfCharsRead, lpCharBuffer, nNumberOfCharsToRead);

                    const TCHAR text[] = TEXT("\r\n");
                    StrAppend(lpCharBuffer, lpNumberOfCharsRead, text);
                    RadWriteConsole(hOutput, ARRAY_X(text) - 1, nullptr, nullptr);
                    SetConsoleCursorInfo(hOutput, &cursor);
                    return TRUE;
                }
                break;

            default:
                if (ir.Event.KeyEvent.bKeyDown)
                {
                    if (pInputControl != nullptr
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

                        // TODO Maybe hold on to extra lines for next call to RadReadConsole
                        // Trailing newlines are dropped, the others become underscores
                        while (!clip.empty() && (clip.back() == L'\r' || clip.back() == L'\n'))
                            clip.pop_back();
                        std::replace(clip.begin(), clip.end(), L'\r', L'_');
                        std::replace(clip.begin(), clip.end(), L'\n', L'_');

                        // Only as much as fits in the buffer
                        const DWORD room = maxchars > *lpNumberOfCharsRead ? maxchars - *lpNumberOfCharsRead : 0;
                        if (clip.size() > room)
                            clip.resize(room);

                        if (!clip.empty())
                        {
                            // TODO if (mode_input & ENABLE_INSERT_MODE)
                            undo.push_back({ Undo::INSERT, offset, clip });
                            ScreenInsert(hOutput, lpCharBuffer, lpNumberOfCharsRead, &offset, clip.c_str());
                        }
                    }
                    else if (ir.Event.KeyEvent.wVirtualKeyCode == TEXT('Z') && ((ir.Event.KeyEvent.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) != 0))
                    {
                        if (!undo.empty())
                        {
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
                        }
                    }
                    else if (ir.Event.KeyEvent.uChar.tChar != TEXT('\0'))
                    {
                        if (mode_input & ENABLE_INSERT_MODE)
                        {
                            if (*lpNumberOfCharsRead >= maxchars)
                                break;  // The buffer is full
                            TCHAR buffer[] = TEXT("_");
                            buffer[0] = ir.Event.KeyEvent.uChar.tChar;
                            undo.push_back({ Undo::INSERT, offset, buffer });
                            ScreenInsert(hOutput, lpCharBuffer, lpNumberOfCharsRead, &offset, buffer);
                        }
                        else
                        {
                            if (offset >= maxchars)
                                break;  // The buffer is full
                            undo.push_back({ Undo::REPLACE, offset, std::tstring(lpCharBuffer, *lpNumberOfCharsRead) });
                            StrOverwrite(lpCharBuffer, lpNumberOfCharsRead, offset++, ir.Event.KeyEvent.uChar.tChar);
                            RadWriteConsole(hOutput, &ir.Event.KeyEvent.uChar.tChar, 1, nullptr, nullptr);
                            if (IsDoubleWidth(ir.Event.KeyEvent.uChar.tChar))
                            {
                                COORD pos = GetConsoleCursorPosition(hOutput);
                                RadWriteConsole(hOutput, BUFFER_X(lpCharBuffer, lpNumberOfCharsRead, offset), nullptr, nullptr);
                                pos.Y -= CalcScroll(hOutput, pos, (SHORT) (*lpNumberOfCharsRead - offset));
                                SetConsoleCursorPosition(hOutput, pos);
                            }
                        }
                    }
                }
                break;
            }

            break;
        }
        }

        // After every edit (only redrawn when the text changed)
        highlighter.Update(lpCharBuffer, *lpNumberOfCharsRead, offset);
    }

    return TRUE;
}

void RadSetHighlight(_In_opt_ RadHighlightFunc highlight)
{
    g_highlight = highlight;
}

BOOL WriteHistory(_In_ HANDLE hOutput)
{
    for (auto it = g_history.rbegin(); it != g_history.rend(); ++it)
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
    for (auto it = g_history.rbegin(); it != g_history.rend(); ++it)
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
