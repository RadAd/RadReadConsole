RadReadConsole
==============

A replacement for the Windows console's line editor: a drop-in for `ReadConsoleW` in line input mode.
It reads the keys itself (with `ReadConsoleInput`) and edits the line, so a program can add to it what the
console's own editor can't do: syntax highlighting, a history picker, undo and paste.

It is used by [RadLine](https://github.com/RadAd/RadLine) to replace cmd.exe's line editor.

Keys
----

| Key | |
|-----|-|
| Left, Right | move the cursor, a word at a time with Ctrl |
| Home, End | move to the start or end of the line |
| Ctrl+Home, Ctrl+End | delete to the start or end of the line |
| Up, Down (or F5) | the previous or next command in the history |
| Page Up, Page Down | the oldest or newest command in the history |
| F8 | the next older command that starts with the text before the cursor (again for the one after) |
| F1, F3 | copy one character, or the rest, of the last command |
| F2 _x_ | copy the last command up to the character _x_ |
| F4 _x_ | delete up to the character _x_ |
| F6 | insert Ctrl+Z (end of file) |
| Backspace, Delete | delete a character, or a word with Ctrl |
| Esc | clear the line |
| Insert | switch between insert and overwrite |
| Ctrl+V | paste: each line but the last runs as a command, as if typed and Enter pressed, and the last is left to edit |
| Ctrl+C | drop the line (shown as `^C`) and any pasted lines still to come |
| Ctrl+Z, Ctrl+Y | undo, redo |
| F7 | [pick from the history](#history) |
| F9 | recall a command by its number: 0 is the oldest, as the F7 list numbers them |
| Alt+F7 | clear the history |
| Enter | end the line |

F1 to F6, F8, F9 and Alt+F7 work as they do in the console's own editor.

The readline (bash) keys for the same things work too: Ctrl+A and Ctrl+E (Home, End), Ctrl+B and Ctrl+F (Left, Right),
Alt+B and Alt+F (a word left or right), Ctrl+P and Ctrl+N (Up, Down), Ctrl+H (Backspace), Ctrl+D (Delete),
Ctrl+W and Alt+Backspace (delete the word before), Alt+D (delete the word after), Ctrl+U and Ctrl+K (delete to the start or end).
A key in `dwCtrlWakeupMask` ends the read instead, as cmd uses Ctrl+D and Ctrl+F for completion with `cmd /F:ON`.

The line stops growing when it fills the buffer (less the two characters for the `\r\n` added on Enter).

While reading, processed input (`ENABLE_PROCESSED_INPUT`) is turned off so that Ctrl+C comes as a key. It ends the read
with an empty line, then sends the Ctrl+C signal (`GenerateConsoleCtrlEvent`) as the key would have:
so cmd still asks "Terminate batch job (Y/N)?" at a `set /p` in a batch file.

Wide characters (Chinese, Japanese, Korean, most emoji) take two cells, and a character made of a surrogate pair
is moved over, deleted and undone as one. A wide character that doesn't fit at the end of a row is put on the next row
by the console, leaving a blank cell, and the editor allows for that.

History
-------

Each line entered is added to the history, unless it is the same as the last one.
The history is RadReadConsole's own, not the console's, and is kept for the life of the process.

F7 shows the history in a list, in a box above or below the line, as the console's own editor does:
oldest at the top, starting on the newest. Up, Down, Page Up, Page Down, Home and End move,
Enter puts the line picked in place of the current line (Up and Down then carry on from it), and Esc or F7 closes the list.

F9 asks for a command number in a box, and puts that command in place of the current line.
Commands are numbered from 0, the oldest, as in the F7 list.

If the `RAD_HISTORY_PIPE` environment variable is set, F7 runs that program instead. The history goes to the program's input (oldest first,
one line each), and the line the program writes out replaces the current line. Any program that picks a line
from its input will do, such as [fzf](https://github.com/junegunn/fzf):

```
set RAD_HISTORY_PIPE=fzf --tac --height=~10 --exact --scheme=history
```

The program gets the current line in the `RAD_LINE` environment variable, and environment variables in the command are expanded
when F7 runs it, so `%RAD_LINE%` puts the current line in the command. For example, to start fzf searching for what has been typed:

```
set RAD_HISTORY_PIPE=fzf --tac --query="%RAD_LINE%"
```

At the prompt cmd leaves `%RAD_LINE%` as it is, as `RAD_LINE` isn't set then; in a batch file write `%%RAD_LINE%%`.
In the command, the line is escaped to stay inside the quotes around it: a `"` becomes `\"`, and backslashes before a `"`
or at the end are doubled, as programs that split their command line the usual way expect. `RAD_LINE` itself has the line as it is.

`WriteHistory` writes the history to a file handle in the same order.

Aliases
-------

On Enter the line's first word is looked up in the console aliases for the executable (`doskey` macros),
and the line is replaced by the alias, as the console's own editor does.
`$1` to `$9`, `$*`, `$G`, `$L`, `$B` and `$T` are replaced. `$T` separates commands, as in the console:
the first is returned and the others are returned by the next reads, shown as if typed (but not added to the history).

API
---

```cpp
#include "RadReadConsole.h"
```

### RadReadConsole

```cpp
BOOL RadReadConsole(HANDLE hConsoleInput, LPVOID lpBuffer, DWORD nNumberOfCharsToRead,
    LPDWORD lpNumberOfCharsRead, PCONSOLE_READCONSOLE_CONTROL pInputControl);
```

The same as `ReadConsoleW`. If the input has neither line input nor echo on, it calls `ReadConsoleW`.

`pInputControl` is optional:
- `nInitialChars`: the line starts with this many characters already in the buffer (and on screen), with the cursor after them.
- `dwCtrlWakeupMask`: a control character in the mask (eg `1 << '\t'` for Tab) ends the read, as `ReadConsoleW` does:
  the line is returned without `\r\n`, one character longer, with the control character in place of the character at the cursor.
  The screen isn't changed, so the caller can read the character it replaced from there.

### RadSetHighlight

```cpp
typedef void (*RadHighlightFunc)(LPCWSTR line, DWORD length, WORD* attributes, WORD defaultAttribute);
void RadSetHighlight(RadHighlightFunc highlight);
```

Sets a function to colour the line, or `nullptr` for none. It is called after each change, with `attributes`
filled with the console's attribute; set the attribute for each character to colour it.

### RadWriteConsole, RadWriteConsoleOutputCharacter

`WriteConsole` and `WriteConsoleOutputCharacter`, showing control characters as `^A` the way the line editor does.

### ExpandAlias

Replaces the line with its console alias, as [on Enter](#aliases), except that it only gives one line: `$T` becomes `&`.

Building
--------

Open `RadReadConsole.sln` in Visual Studio. It builds a static library, and `Test`, a program to try it:
it reads lines with RadReadConsole until `exit`, and `switch` changes between RadReadConsole and `ReadConsoleW`.
