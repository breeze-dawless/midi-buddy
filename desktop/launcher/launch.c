// MIDI-Buddy launcher: starts Programmdateien\MIDI-Buddy.exe next to this file.
#include <windows.h>
#include <wchar.h>
int WINAPI wWinMain(HINSTANCE h, HINSTANCE p, PWSTR cmd, int show) {
  wchar_t dir[MAX_PATH], exe[MAX_PATH], work[MAX_PATH], line[2 * MAX_PATH + 8];
  DWORD n = GetModuleFileNameW(NULL, dir, MAX_PATH);
  if (!n || n >= MAX_PATH) return 1;
  wchar_t *s = wcsrchr(dir, L'\\'); if (s) *s = 0;
  swprintf(work, MAX_PATH, L"%ls\\Programmdateien", dir);
  swprintf(exe, MAX_PATH, L"%ls\\MIDI-Buddy.exe", work);
  if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) {
    MessageBoxW(NULL, L"Der Ordner \"Programmdateien\" fehlt oder ist unvollständig.\nBitte den ganzen MIDI-Buddy-Ordner zusammen kopieren.", L"MIDI-Buddy", MB_ICONERROR);
    return 1;
  }
  swprintf(line, 2 * MAX_PATH + 8, L"\"%ls\" %ls", exe, cmd ? cmd : L"");
  STARTUPINFOW si = { sizeof si }; PROCESS_INFORMATION pi;
  if (!CreateProcessW(exe, line, NULL, NULL, FALSE, 0, NULL, work, &si, &pi)) {
    MessageBoxW(NULL, L"MIDI-Buddy konnte nicht gestartet werden.", L"MIDI-Buddy", MB_ICONERROR);
    return 1;
  }
  AllowSetForegroundWindow(pi.dwProcessId);
  CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
  return 0;
}
