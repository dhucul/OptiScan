// OptiScan.cpp : Defines the entry point for the application.
//

#include "framework.h"
#include "OptiScan.h"
#include "OptiScanUi.h"
#include "OptiScanWorkflowHost.h"
#include "BatchPrescan.h"
#include "Recording.h"

#include "AccessibleAnnounce.h"
#include "Drive.h"
#include "FileUtils.h"
#include "FontLoader.h"
#include "GuiInput.h"
#include "GuiSink.h"
#include "GuiWorker.h"
#include "InterruptHandler.h"
#include "MainMenu.h"
#include "Theme.h"
#include "UiSound.h"
#include "GlobalOptions.h"
#include <commctrl.h>
#include <string>
#include <mutex>
#include <vector>

// Progress.h (pulled in via OptiScanWorkflowHost.h) does `#undef min` / `#undef max`,
// which would otherwise break the legacy `min(a, b)` / `max(a, b)` calls in
// the GUI layout / paint code (which freely mix int / long / size_t). Restore
// the original Windows-style macros so the existing call sites keep working.
#undef min
#undef max
#define min(a, b) (((a) < (b)) ? (a) : (b))
#define max(a, b) (((a) < (b)) ? (b) : (a))

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "comctl32.lib")

// Global Variables:
HINSTANCE hInst;                                // current instance
WCHAR szTitle[MAX_LOADSTRING];                  // The title bar text
WCHAR szWindowClass[MAX_LOADSTRING];            // the main window class name
static bool          g_isClosing = false;
static constexpr UINT_PTR kDeferredExitTimer = 0x4F50;

static void RequestCleanShutdown(HWND hWnd);
static constexpr UINT_PTR kWorkerPoll = 0x4F51;
static std::mutex g_completionMutex;
struct CompletedJob {
    uint64_t id = 0;
    int outcome = 1;
};
static CompletedJob g_completed;

static void NotifyCompletion(HWND window, uint64_t id, int outcome) {
    {
        std::lock_guard<std::mutex> lock(g_completionMutex);
        g_completed = {id, outcome};
    }
    // The UI timer also checks the mailbox if the queue rejects this wakeup.
    PostMessageW(window, WM_APP_WORKER_DONE, 0, 0);
}


// Keep each batch result visibly separate, including its name and outcome.
// AppendInfoText shares the stream's FIFO and accessible output mirror.
static void AppendBatchBoundary(size_t step, size_t total, int choice,
                                const wchar_t* outcome = nullptr)
{
    if (choice < 1 || choice > 34) return;
    std::wstring label = CommandLabels[choice - 1];
    const size_t last = label.find_last_not_of(L" *");
    if (last != std::wstring::npos) label.resize(last + 1);
    const std::wstring rule(64, L'\x2550');
    std::wstring text = L"\r\n\r\n" + rule + L"\r\n";
    text += outcome ? L"END OF BATCH STEP " : L"BATCH STEP ";
    text += std::to_wstring(step) + L" OF " + std::to_wstring(total) + L"\r\n";
    text += label + L"\r\n";
    if (outcome) text += L"Status: " + std::wstring(outcome) + L"\r\n";
    text += rule + L"\r\n\r\n";
    AppendInfoText(hInfoEdit, text.c_str());
}

// Forward declarations of functions kept in this code module:
ATOM                MyRegisterClass(HINSTANCE hInstance);
BOOL                InitInstance(HINSTANCE, int);
LRESULT CALLBACK    WndProc(HWND, UINT, WPARAM, LPARAM);
INT_PTR CALLBACK    About(HWND, UINT, WPARAM, LPARAM);

// Detect Wine via its own ntdll export. Wine deliberately exposes
// wine_get_version so apps that don't work under it can refuse to run; the
// symbol does not exist in real Windows ntdll, so this is unambiguous.
static bool IsRunningUnderWine()
{
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll) return false;
    return GetProcAddress(ntdll, "wine_get_version") != nullptr;
}

// Detect common hypervisors via SMBIOS strings the system already exposed
// through the registry. Avoids the CPUID hypervisor bit, which false-positives
// on bare-metal Windows 11 with Hyper-V / VBS / WSL2 enabled.
static bool IsRunningInVirtualMachine()
{
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
            L"HARDWARE\\DESCRIPTION\\System\\BIOS",
            0, KEY_READ, &hKey) != ERROR_SUCCESS) {
        return false;
    }

    auto readStr = [&](LPCWSTR name) -> std::wstring {
        wchar_t buf[256] = {};
        DWORD cb = sizeof(buf) - sizeof(wchar_t);
        DWORD type = 0;
        if (RegQueryValueExW(hKey, name, nullptr, &type,
                             reinterpret_cast<LPBYTE>(buf), &cb) == ERROR_SUCCESS
            && (type == REG_SZ || type == REG_EXPAND_SZ)) {
            return std::wstring(buf);
        }
        return {};
    };

    std::wstring manufacturer = readStr(L"SystemManufacturer");
    std::wstring product      = readStr(L"SystemProductName");
    std::wstring biosVendor   = readStr(L"BIOSVendor");
    std::wstring baseBoardMfg = readStr(L"BaseBoardManufacturer");
    RegCloseKey(hKey);

    auto toLower = [](std::wstring s) {
        for (auto& c : s) {
            if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c + (L'a' - L'A'));
        }
        return s;
    };
    const std::wstring m  = toLower(manufacturer);
    const std::wstring p  = toLower(product);
    const std::wstring b  = toLower(biosVendor);
    const std::wstring bb = toLower(baseBoardMfg);
    const std::wstring all = m + L"|" + p + L"|" + b + L"|" + bb;

    // Unambiguous vendor markers — none of these appear on real consumer
    // hardware. "innotek gmbh" is VirtualBox's board manufacturer string.
    static const wchar_t* const markers[] = {
        L"vmware",
        L"virtualbox",
        L"innotek gmbh",
        L"qemu",
        L"bochs",
        L"xen",             // safe: "xen" is not a substring of "xeon"
        L"parallels",
        L"kvm",
    };
    for (const wchar_t* marker : markers) {
        if (all.find(marker) != std::wstring::npos) return true;
    }

    // Hyper-V guest: requires BOTH "Microsoft Corporation" manufacturer and
    // "Virtual Machine" product name. The pair, not either token alone — a
    // real Surface lists "Microsoft Corporation" with a real product name.
    if (m.find(L"microsoft corporation") != std::wstring::npos
        && p.find(L"virtual machine") != std::wstring::npos) {
        return true;
    }
    return false;
}

// Honour an override so a false positive (or a developer testing in a VM)
// isn't a dead-end without a code change.
static bool VmCheckOverridden()
{
    wchar_t buf[8] = {};
    DWORD n = GetEnvironmentVariableW(L"OPTISCAN_ALLOW_VM", buf, _countof(buf));
    return n > 0 && n < _countof(buf) && buf[0] == L'1';
}

int APIENTRY wWinMain(_In_ HINSTANCE hInstance,
                     _In_opt_ HINSTANCE hPrevInstance,
                     _In_ LPWSTR    lpCmdLine,
                     _In_ int       nCmdShow)
{
    UNREFERENCED_PARAMETER(hPrevInstance);
    UNREFERENCED_PARAMETER(lpCmdLine);

    // OptiScan drives physical optical hardware via raw SCSI / MMC commands.
    // Wine's CD-ROM layer and hypervisor SCSI passthrough do not forward these
    // reliably, so quality readings (C2/BLER/jitter/offset/subchannel) would
    // be meaningless or misleading. Refuse to run unless explicitly overridden.
    if (!VmCheckOverridden()) {
        const bool wine = IsRunningUnderWine();
        const bool vm   = !wine && IsRunningInVirtualMachine();
        if (wine || vm) {
            LPCWSTR body = wine
                ? L"OptiScan is disabled under Wine.\n\n"
                  L"This tool issues raw SCSI / MMC commands to physical optical "
                  L"drives. Wine's CD-ROM layer does not forward these reliably, "
                  L"so quality scans, C2/BLER readings, offsets and subchannel "
                  L"results would be inaccurate or misleading."
                : L"OptiScan is disabled inside virtual machines.\n\n"
                  L"This tool issues raw SCSI / MMC commands to physical optical "
                  L"drives. Hypervisor SCSI passthrough does not forward these "
                  L"reliably, so quality scans, C2/BLER readings, offsets and "
                  L"subchannel results would be inaccurate or misleading.\n\n"
                  L"If this is a false positive, set OPTISCAN_ALLOW_VM=1 in the "
                  L"environment to bypass this check.";
            MessageBoxW(nullptr, body, L"OptiScan",
                        MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
            return 0;
        }
    }

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    INITCOMMONCONTROLSEX commonControls{};
    commonControls.dwSize = sizeof(commonControls);
    commonControls.dwICC = ICC_PROGRESS_CLASS;
    InitCommonControlsEx(&commonControls);
    LoadLibraryW(L"Msftedit.dll");

    if (!InitializeUiResources()) {
        MessageBoxW(nullptr, L"GDI+ could not be initialized. OptiScan cannot render its interface.",
            L"OptiScan", MB_OK | MB_ICONERROR);
        return FALSE;
    }

    // Load the bundled Inter + JetBrains Mono fonts into this process (GDI +
    // GDI+) now that GDI+ is up and before any control fonts are created or the
    // window paints. If embedding ever fails the resolvers fall back to stock
    // Windows faces, so the UI still renders.
    LoadBundledFonts(hInstance);

    // Apply the persisted theme before any window paints (falls back to
    // kDefaultTheme when nothing is saved).
    InitializeTheme();

    // Initialize global strings
    LoadStringW(hInstance, IDS_APP_TITLE, szTitle, MAX_LOADSTRING);
    LoadStringW(hInstance, IDC_OPTISCAN, szWindowClass, MAX_LOADSTRING);
    MyRegisterClass(hInstance);
    RegisterUiClasses(hInstance);

    // Perform application initialization:
    if (!InitInstance (hInstance, nCmdShow))
    {
        return FALSE;
    }

    HACCEL hAccelTable = LoadAccelerators(hInstance, MAKEINTRESOURCE(IDC_OPTISCAN));

    MSG msg;

    // Main message loop:
    BOOL messageResult = 0;
    while ((messageResult = GetMessage(&msg, nullptr, 0, 0)) != 0)
    {
        if (messageResult == -1) break;
        // Accelerators win first, then the dialog manager so Tab / Shift+Tab
        // move keyboard focus between the buttons and the output controls.
        // Without IsDialogMessage a plain window does no tab navigation, so
        // none of the controls (including the accessible output EDIT) would
        // be reachable from the keyboard.
        //
        // Translate against the top-level window, not msg.hwnd: the generated
        // WM_COMMAND must reach the main WndProc even when a child control
        // (a button, or the accessible EDIT) currently holds focus. Otherwise
        // Ctrl+Shift+A would be swallowed by the focused child.
        HWND accelTarget = g_hMainWnd ? g_hMainWnd : msg.hwnd;
        if (TranslateAccelerator(accelTarget, hAccelTable, &msg))
        {
            continue;
        }
        // Enter activates the focused command button. The dialog manager
        // reserves Enter for a default button, of which the main window has
        // none, so it would otherwise be swallowed. Ignore auto-repeat (bit 30)
        // so a held key doesn't fire the command repeatedly.
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN && g_hMainWnd &&
            (msg.lParam & 0x40000000) == 0)
        {
            HWND focused = GetFocus();
            if (focused && IsChild(g_hMainWnd, focused))
            {
                const int ctrlId = GetDlgCtrlID(focused);
                if (ctrlId == IDC_MAP_SIZE ||
                    (ctrlId >= IDC_INFO_BUTTON1 && ctrlId <= IDC_INFO_BUTTON1 + COMMAND_BUTTON_COUNT - 1))
                {
                    SendMessageW(g_hMainWnd, WM_COMMAND,
                                 MAKEWPARAM(ctrlId, BN_CLICKED), (LPARAM)focused);
                    continue;
                }
            }
        }
        // Esc must never close the program. IsDialogMessageW (below) treats this
        // window like a dialog box: when a command button (or the main window)
        // holds focus, it translates Esc into WM_CLOSE / WM_COMMAND(IDCANCEL),
        // and our WM_CLOSE handler runs RequestCleanShutdown - so the app quits.
        // Mouse users rarely have a button focused when pressing Esc, but
        // keyboard and screen-reader users (NVDA auto-enables accessible mode)
        // routinely Tab focus onto a button and press Esc expecting "go back" /
        // "do nothing", which would silently exit. Swallow Esc here, before the
        // dialog manager sees it, whenever focus is inside the main window. Modal
        // prompts and the About box run their own message loops, so their
        // Esc = Cancel behaviour is unaffected.
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE && g_hMainWnd)
        {
            HWND focused = GetFocus();
            if (focused && (focused == g_hMainWnd || IsChild(g_hMainWnd, focused)))
            {
                if (GetSurfaceMapMode() == SurfaceMapMode::Expanded)
                    SetSurfaceMapMode(g_hMainWnd, SurfaceMapMode::Inline);
                continue;
            }
        }
        if (g_hMainWnd && IsDialogMessageW(g_hMainWnd, &msg))
        {
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    const int result = (int)msg.wParam;

    DestroyUiResources();

    return result;
}



//
//  FUNCTION: MyRegisterClass()
//
//  PURPOSE: Registers the window class.
//
ATOM MyRegisterClass(HINSTANCE hInstance)
{
    WNDCLASSEXW wcex;

    wcex.cbSize = sizeof(WNDCLASSEX);

    wcex.style          = CS_HREDRAW | CS_VREDRAW;
    wcex.lpfnWndProc    = WndProc;
    wcex.cbClsExtra     = 0;
    wcex.cbWndExtra     = 0;
    wcex.hInstance      = hInstance;
    wcex.hIcon = LoadIcon(hInstance, MAKEINTRESOURCE(IDI_OPTISCAN));
    wcex.hCursor        = LoadCursor(nullptr, IDC_ARROW);
    wcex.hbrBackground  = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wcex.lpszMenuName = MAKEINTRESOURCEW(IDC_OPTISCAN);
    wcex.lpszClassName  = szWindowClass;
    wcex.hIconSm        = LoadIcon(wcex.hInstance, MAKEINTRESOURCE(IDI_SMALL));

    return RegisterClassExW(&wcex);
}

// Return the top-level menu-bar submenu that directly contains cmdId, or null.
// Used to locate the View menu (by IDM_TOGGLE_ACCESSIBLE, unique to it) so a
// submenu can be appended without depending on a fixed position. Mirrors the
// MenuContainsCommand pattern in OptiScanUiMenu.cpp.
static HMENU FindMenuContaining(HMENU bar, UINT cmdId)
{
    if (!bar) return nullptr;
    const int barCount = GetMenuItemCount(bar);
    for (int i = 0; i < barCount; ++i)
    {
        HMENU sub = GetSubMenu(bar, i);
        if (!sub) continue;
        const int count = GetMenuItemCount(sub);
        for (int j = 0; j < count; ++j)
        {
            if (GetMenuItemID(sub, j) == cmdId) return sub;
        }
    }
    return nullptr;
}

// Build the View > Click sound submenu from UiSound::ClickStyleTable() so the
// menu and the waveform table never drift. Item i gets command id
// (IDM_SOUND_FIRST + i), which the WM_COMMAND handler maps straight back to a
// ClickStyle; the current pick is radio-checked by the caller.
static void BuildClickSoundMenu(HWND hWnd)
{
    HMENU bar = GetMenu(hWnd);
    if (!bar) return;
    HMENU view = FindMenuContaining(bar, IDM_TOGGLE_ACCESSIBLE);
    if (!view) return;

    HMENU sub = CreatePopupMenu();
    if (!sub) return;

    const auto& table = UiSound::ClickStyleTable();
    for (size_t i = 0; i < table.size(); ++i)
    {
        // Stay within the reserved command-id range (defensive; the table is
        // far smaller than the range today).
        if (IDM_SOUND_FIRST + static_cast<int>(i) > IDM_SOUND_LAST) break;
        AppendMenuW(sub, MF_STRING,
                    (UINT_PTR)(IDM_SOUND_FIRST + i), table[i].menuLabel);
    }

    AppendMenuW(view, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(view, MF_POPUP, (UINT_PTR)sub, L"Click &sound");
}

//
//   FUNCTION: InitInstance(HINSTANCE, int)
//
//   PURPOSE: Saves instance handle and creates main window
//
//   COMMENTS:
//
//        In this function, we save the instance handle in a global variable and
//        create and display the main program window.
//
BOOL InitInstance(HINSTANCE hInstance, int nCmdShow)
{
   hInst = hInstance; // Store instance handle in our global variable

   // Start in accessible mode automatically if a screen reader is running, so
   // NVDA/JAWS users get the readable EDIT mirror without hunting for a toggle.
   // They can still flip it with View > Accessible output (Ctrl+Shift+A).
   BOOL screenReaderRunning = FALSE;
   SystemParametersInfoW(SPI_GETSCREENREADER, 0, &screenReaderRunning, 0);
   SetInitialAccessibleMode(screenReaderRunning != FALSE);

   // Load the saved menu-click sound so the correct waveform plays and the
   // View > Click sound radio group reflects it below.
   UiSound::InitClickStyle();

   RECT workArea;
   SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);

   const int workWidth = workArea.right - workArea.left;
   const int workHeight = workArea.bottom - workArea.top;
   SetUiScale(ComputeUiScale(GetDpiForSystem(), workArea));
   const int desiredWidth = ScalePx(3200);
   const int desiredHeight = ScalePx(1800);
   const int windowWidth = min(desiredWidth, max(ScalePx(1200), workWidth - ScalePx(80)));
   const int windowHeight = min(desiredHeight, max(ScalePx(780), workHeight - ScalePx(80)));
   const int windowX = workArea.left + max(0, (workWidth - windowWidth) / 2);
   const int windowY = workArea.top + max(0, (workHeight - windowHeight) / 2);

   HWND hWnd = CreateWindowW(szWindowClass, szTitle, WS_OVERLAPPEDWINDOW,
      windowX, windowY, windowWidth, windowHeight, nullptr, nullptr, hInstance, nullptr);

   if (!hWnd)
   {
      return FALSE;
   }

   g_hMainWnd = hWnd;
   AccessibleAnnounce::Init(hWnd);

   // Mirror every command button into a categorised Operations menu, so all
   // options are reachable by keyboard (Alt, arrows, first-letter jump, Enter)
   // without tabbing through the whole grid.
   BuildOperationsMenu(hWnd);

   // Build the View > Click sound submenu from the sound table (must run
   // before the radio check below so its items exist).
   BuildClickSoundMenu(hWnd);

   // Reflect the active theme and click sound in their View radio groups.
   if (HMENU bar = GetMenu(hWnd))
   {
       CheckMenuRadioItem(bar, IDM_THEME_GRAPHITE, IDM_THEME_APPLELIGHT,
                          IDM_THEME_GRAPHITE + static_cast<int>(CurrentThemeId()),
                          MF_BYCOMMAND);
       const int soundLast = IDM_SOUND_FIRST +
           static_cast<int>(UiSound::ClickStyleTable().size()) - 1;
       CheckMenuRadioItem(bar, IDM_SOUND_FIRST, soundLast,
                          IDM_SOUND_FIRST + static_cast<int>(UiSound::GetClickStyle()),
                          MF_BYCOMMAND);
   }

   ShowWindow(hWnd, nCmdShow);
   UpdateWindow(hWnd);

   BindGuiSinksToMainWindow(hWnd);

   return TRUE;
}

// Apply a theme chosen from the View > Theme menu: switch + persist, update the
// radio check, and note it in the log. Existing explicitly-coloured output
// keeps its colours; heuristic-coloured lines and new output re-theme on the
// repaint SetActiveTheme triggers.
// View > Clear output posts a command-button id directly (see OptiScan.rc), so
// it silently follows the button order. When the FE/TE and Erase CD-RW buttons
// were inserted, kClearButtonIndex shifted but the menu item did not -- leaving
// "Clear output" wired to Batch run. Pin it so the next insertion breaks the
// build instead of the menu.
static_assert(IDC_INFO_BUTTON36 - IDC_INFO_BUTTON1 == kClearButtonIndex,
              "View > Clear output in OptiScan.rc must post the Clear command's id");

static void CheckThemeMenuRadio(HWND hWnd, ThemeId id)
{
    if (HMENU bar = GetMenu(hWnd))
    {
        CheckMenuRadioItem(bar, IDM_THEME_GRAPHITE, IDM_THEME_APPLELIGHT,
                           IDM_THEME_GRAPHITE + static_cast<int>(id), MF_BYCOMMAND);
    }
}

static void ApplyThemeFromMenu(HWND hWnd, ThemeId id)
{
    if (id == CurrentThemeId()) return;
    ApplyThemeAndPersist(id);
    CheckThemeMenuRadio(hWnd, id);
    WCHAR line[192];
    wsprintfW(line, L"\r\n>>> Theme: %s\r\n", ThemeName(id));
    AppendInfoText(hInfoEdit, line);
}

// Apply a menu-click sound chosen from View > Click sound: switch the active
// waveform, persist it, update the radio check, note it in the log, and play
// the newly-chosen sound once as immediate feedback. Skipped audibly under a
// screen reader, where the synthesized click is redundant noise (matches the
// button-press handler's guard).
static void ApplyClickStyleFromMenu(HWND hWnd, UiSound::ClickStyle style)
{
    UiSound::SetClickStyle(style);
    UiSound::SaveClickStyleToRegistry(style);
    if (HMENU bar = GetMenu(hWnd))
    {
        const int soundLast = IDM_SOUND_FIRST +
            static_cast<int>(UiSound::ClickStyleTable().size()) - 1;
        CheckMenuRadioItem(bar, IDM_SOUND_FIRST, soundLast,
                           IDM_SOUND_FIRST + static_cast<int>(style), MF_BYCOMMAND);
    }
    WCHAR line[128];
    wsprintfW(line, L"\r\n>>> Click sound: %s\r\n", UiSound::ClickStyleLabel(style));
    AppendInfoText(hInfoEdit, line);
    if (!IsAccessibleMode()) UiSound::PlayMenuClickSound();
}

static void ResetThemeFromMenu(HWND hWnd)
{
    // No "already on that theme" early-out here, unlike ApplyThemeFromMenu: the
    // saved value is what this clears, and it is independent of what is on
    // screen. Running while already showing the default is the normal case and
    // still has work to do.
    ResetThemeToDefault();
    CheckThemeMenuRadio(hWnd, CurrentThemeId());
    WCHAR line[192];
    wsprintfW(line, L"\r\n>>> Theme reset to default: %s\r\n",
              ThemeName(CurrentThemeId()));
    AppendInfoText(hInfoEdit, line);
}

//
//  FUNCTION: WndProc(HWND, UINT, WPARAM, LPARAM)
//
//  PURPOSE: Processes messages for the main window.
//
//  WM_COMMAND  - process the application menu
//  WM_PAINT    - Paint the main window
//  WM_DESTROY  - post a quit message and return
//
//
LRESULT CALLBACK WndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    intptr_t promptResult = 0;
    if (GuiInput::HandleOwnerMessage(message, lParam, &promptResult))
        return static_cast<LRESULT>(promptResult);
    switch (message)
    {
    case WM_CREATE:
        UpdateUiScale(hWnd, GetDpiForWindow(hWnd));
        if (!SetTimer(hWnd, kWorkerPoll, 250, nullptr)) return -1;
        CreateMainControls(hWnd);
        break;
    case WM_GETOBJECT:
        {
            // Provide the UIA root provider (for screen-reader notification
            // events). Any other object id falls through to the default
            // MSAA/UIA handling so the standard controls stay accessible.
            bool handled = false;
            LRESULT result = AccessibleAnnounce::HandleGetObject(hWnd, wParam, lParam, handled);
            if (handled) return result;
            return DefWindowProc(hWnd, message, wParam, lParam);
        }
    case WM_DPICHANGED:
        {
            RECT* suggested = (RECT*)lParam;
            if (suggested)
            {
                SetWindowPos(hWnd, nullptr,
                    suggested->left,
                    suggested->top,
                    suggested->right - suggested->left,
                    suggested->bottom - suggested->top,
                    SWP_NOZORDER | SWP_NOACTIVATE);
            }

            const UINT dpi = HIWORD(wParam) ? HIWORD(wParam) : LOWORD(wParam);
            if (UpdateUiScale(hWnd, dpi))
            {
                CreateUiFonts();
                ApplyUiFonts();
                ApplyUiVisualTone();
            }
            LayoutMainControls(hWnd);
            InvalidateRect(hWnd, nullptr, TRUE);
        }
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_LBUTTONDOWN:
        if (HandleSidebarClick(hWnd, (short)LOWORD(lParam), (short)HIWORD(lParam)))
            return 0;
        break;
    case WM_MOUSEMOVE:
        HandleSidebarHover(hWnd, (short)LOWORD(lParam), (short)HIWORD(lParam));
        break;
    case WM_MOUSELEAVE:
        HandleSidebarHover(hWnd, -1, -1);
        break;
    case WM_SIZE:
        LayoutMainControls(hWnd);
        InvalidateRect(hWnd, nullptr, TRUE);
        break;
    case WM_WINDOWPOSCHANGED:
        {
            LRESULT result = DefWindowProc(hWnd, message, wParam, lParam);
            HMONITOR monitor = GetNearestMonitor(hWnd);
            if (monitor && monitor != gUiMonitor)
            {
                if (UpdateUiScale(hWnd, GetDpiForWindow(hWnd)))
                {
                    CreateUiFonts();
                    ApplyUiFonts();
                    ApplyUiVisualTone();
                }
                LayoutMainControls(hWnd);
                InvalidateRect(hWnd, nullptr, TRUE);
            }
            return result;
        }
    case WM_CTLCOLORSTATIC:
        return HandleControlColorStatic(hWnd, (HDC)wParam, (HWND)lParam);
    case WM_CTLCOLOREDIT:
        return HandleControlColorEdit((HDC)wParam);
    case WM_DRAWITEM:
        DrawCommandButton((const DRAWITEMSTRUCT*)lParam);
        return TRUE;
    case WM_COMMAND:
        {
            if (g_isClosing) return 0;
            int wmId = LOWORD(wParam);

            // Click sound picks share a reserved contiguous command-id range
            // (their submenu is built dynamically), so route them here rather
            // than as fixed switch cases. Item id maps directly to ClickStyle.
            const int soundCount = static_cast<int>(UiSound::ClickStyleTable().size());
            if (wmId >= IDM_SOUND_FIRST && wmId < IDM_SOUND_FIRST + soundCount)
            {
                ApplyClickStyleFromMenu(hWnd,
                    UiSound::ClickStyleTable()[wmId - IDM_SOUND_FIRST].id);
                return 0;
            }

            // Parse the menu selections:
            switch (wmId)
            {
            case IDC_MAP_SIZE:
                if (HIWORD(wParam) == BN_CLICKED && GetSurfaceMapMode() != SurfaceMapMode::None)
                    SetSurfaceMapMode(hWnd, GetSurfaceMapMode() == SurfaceMapMode::Expanded
                        ? SurfaceMapMode::Inline : SurfaceMapMode::Expanded);
                return 0;
            case IDC_DISABLE_ISRC:
                if (HIWORD(wParam) == BN_CLICKED && !GuiWorker::IsRunning())
                {
                    GlobalOptions::SetIsrcScanningDisabled(
                        IsDlgButtonChecked(hWnd, IDC_DISABLE_ISRC) == BST_CHECKED);
                }
                return 0;
            case IDC_INFO_BUTTON1:
            case IDC_INFO_BUTTON2:
            case IDC_INFO_BUTTON3:
            case IDC_INFO_BUTTON4:
            case IDC_INFO_BUTTON5:
            case IDC_INFO_BUTTON6:
            case IDC_INFO_BUTTON7:
            case IDC_INFO_BUTTON8:
            case IDC_INFO_BUTTON9:
            case IDC_INFO_BUTTON10:
            case IDC_INFO_BUTTON11:
            case IDC_INFO_BUTTON12:
            case IDC_INFO_BUTTON13:
            case IDC_INFO_BUTTON14:
            case IDC_INFO_BUTTON15:
            case IDC_INFO_BUTTON16:
            case IDC_INFO_BUTTON17:
            case IDC_INFO_BUTTON18:
            case IDC_INFO_BUTTON19:
            case IDC_INFO_BUTTON20:
            case IDC_INFO_BUTTON21:
            case IDC_INFO_BUTTON22:
            case IDC_INFO_BUTTON23:
            case IDC_INFO_BUTTON24:
            case IDC_INFO_BUTTON25:
            case IDC_INFO_BUTTON26:
            case IDC_INFO_BUTTON27:
            case IDC_INFO_BUTTON28:
            case IDC_INFO_BUTTON29:
            case IDC_INFO_BUTTON30:
            case IDC_INFO_BUTTON31:
            case IDC_INFO_BUTTON32:
            case IDC_INFO_BUTTON33:
            case IDC_INFO_BUTTON34:
            case IDC_INFO_BUTTON35:
            case IDC_INFO_BUTTON36:
            case IDC_INFO_BUTTON37:
                if (HIWORD(wParam) == BN_CLICKED)
                {
                    // The screen reader already announces the button press, so
                    // the synthesized click is redundant noise in that mode.
                    if (!IsAccessibleMode()) UiSound::PlayMenuClickSound();
                    const int commandIndex = wmId - IDC_INFO_BUTTON1;
                    // Commands can also arrive from the Operations menu while enlarged.
                    SetSurfaceMapMode(hWnd, SurfaceMapMode::None);
                    if (commandIndex == kClearButtonIndex)
                    {
                        // While a workflow is running, the Clear button acts
                        // as a Cancel; otherwise it clears the output panel.
                        if (GuiWorker::IsRunning())
                        {
                            GuiWorker::RequestCancel();
                            AppendInfoText(hInfoEdit,
                L"(Cancellation requested - will stop at next checkpoint.)\r\n");
                        }
                        else
                        {
                            GuiSink::ClearOutput();
                        }
                    }
                    else if (commandIndex == kExitButtonIndex)
                    {
                        SetTimer(hWnd, kDeferredExitTimer, 90, nullptr);
                    }
                    else if (commandIndex == kBatchButtonIndex)
                    {
                        // Batch run: prompt for a list of menu numbers, then
                        // prepare and refresh the source for each dependent
                        // operation, then dispatch in the requested order.
                        if (GuiWorker::IsRunning())
                        {
                            AppendInfoText(hInfoEdit,
                                L"(Another operation is already running. Click "
                                L"'Clear info box' to request cancellation.)\r\n");
                        }
                        else
                        {
                            WCHAR line[256];
                            wsprintfW(line, L"\r\n>>> %s\r\n",
                                     CommandLabels[commandIndex]);
                            AppendInfoText(hInfoEdit, line);
                            AccessibleAnnounce::Announce(L"Batch run started.");

                            HWND hWndCopy = hWnd;
                            SetMenuButtonsEnabled(false);
                            bool started = GuiWorker::RunAsync(
                                [hWndCopy]() {
                                    bool ok = false;
                                    std::string raw = GuiInput::PromptString(
                                        "Batch run",
                                        "Enter menu numbers to run, separated by spaces or commas\n"
                                        "(valid range: 1-34; duplicates ignored; example: 7 8 9 10)",
                                        std::string(), &ok);
                                    if (!ok) {
                                        Console::Info("Batch cancelled.\n");
                                        GuiWorker::SetOutcome(2);
                                        return;
                                    }
                                    std::vector<int> choices = ParseBatchChoices(raw);
                                    if (choices.empty()) {
                                        Console::Error("No valid menu numbers in input. Batch cancelled.\n");
                                        return;
                                    }

                                    {
                                        std::string summary = "Batch will run, in order: ";
                                        for (size_t i = 0; i < choices.size(); i++) {
                                            if (i > 0) summary += ", ";
                                            summary += std::to_string(choices[i]);
                                        }
                                        summary += "\n";
                                        Console::Info(summary.c_str());
                                    }

                                    // Prepare each step when it begins. A file-write step
                                    // can therefore precede a read of the newly written disc.

                                    // How the loop ended, so the closing line reports what actually
                                    // happened. This used to print "Batch complete." unconditionally
                                    // — including after a cancel or an abort, which read as success.
                                    enum class BatchEnd { Completed, Cancelled, DiscGone, StepFailed };
                                    BatchEnd batchEnd = BatchEnd::Completed;
                                    int stopStatus = 1;
                                    size_t stepsRun = 0;
                                    BatchPrescan batchPrescan;

                                    for (size_t i = 0; i < choices.size(); i++) {
                                        if (g_interrupt.IsInterrupted()) {
                                            Console::Warning("Batch cancelled by user.\n");
                                            batchEnd = BatchEnd::Cancelled;
                                            break;
                                        }
                                        int choice = choices[i];
                                        AppendBatchBoundary(i + 1, choices.size(), choice);
                                        // `choice` is the displayed button number; map it to
                                        // the stable op id the dispatcher expects.
                                        const int batchOpId = ButtonToMenuChoice(choice - 1);
                                        ScopedBalanceRefresh balanceRefresh(g_copier.GetDriveRef(), batchOpId);
                                        bool freshlyScanned = false;
                                        if (batchOpId != 25 && ButtonNeedsDrive(choice - 1)) {
                                            const bool needsAudio = ButtonNeedsAudioDisc(choice - 1);
                                            if (!EnsureDriveOpen(hWndCopy, &freshlyScanned, needsAudio, needsAudio)) {
                                                batchEnd = g_interrupt.IsInterrupted()
                                                    ? BatchEnd::Cancelled : BatchEnd::StepFailed;
                                                AppendBatchBoundary(i + 1, choices.size(), choice,
                                                    g_interrupt.IsInterrupted() ? L"CANCELLED" : L"NOT RUN");
                                                break;
                                            }
                                        }
                                        // EnsureDriveOpen can supply the shared scan even when
                                        // the opening step is a drive-information operation.
                                        if (freshlyScanned && ButtonNeedsAudioDisc(choice - 1) && g_hasTOC)
                                            batchPrescan.RecordFreshScan(g_audioDrive);
                                        if (ButtonNeedsPrescan(choice - 1)) {
                                            const bool prepared = batchPrescan.Prepare(freshlyScanned,
                                                g_audioDrive, g_hasTOC, g_disc.mediaIdentity,
                                                [] { return g_interrupt.IsInterrupted()
                                                    ? std::optional<MediaIdentity>{}
                                                    : g_copier.GetDriveRef().ReadMediaIdentity(); },
                                                [] { return !g_interrupt.IsInterrupted() &&
                                                    ReselectSourceDriveIfMultiple() && RefreshDisc(); });
                                            if (!prepared || g_interrupt.IsInterrupted() || !g_hasTOC) {
                                                batchEnd = g_interrupt.IsInterrupted()
                                                    ? BatchEnd::Cancelled : BatchEnd::DiscGone;
                                                AppendBatchBoundary(i + 1, choices.size(), choice,
                                                    g_interrupt.IsInterrupted() ? L"CANCELLED" : L"NOT RUN");
                                                break;
                                            }
                                        }
                                        if (batchOpId != 25 && ButtonNeedsDrive(choice - 1))
                                            PrintDriveIdentity(g_audioDrive);
                                        int stepStatus =
                                            DispatchMenuChoice(g_copier, g_disc, g_workDir,
                                                               g_audioDrive, g_hasTOC,
                                                               batchOpId);
                                        AppendBatchBoundary(i + 1, choices.size(), choice,
                                            CompletionOutcome(stepStatus, g_interrupt.IsInterrupted()) == 2 ? L"CANCELLED"
                                                : (stepStatus == 0 ? L"COMPLETED" : stepStatus == 3 ? L"RECORDED WITH DIFFERENCES" :
                                                   stepStatus == 4 ? L"RECORDED, VERIFICATION INCONCLUSIVE" :
                                                   stepStatus == 5 ? L"SAO LAYOUT AND COMPARED AUDIO MATCH, ARCHIVE UNVERIFIED" : L"FAILED"));
                                        batchPrescan.FinishStep(batchOpId, g_audioDrive, g_hasTOC,
                                            stepStatus == 0 && !g_interrupt.IsInterrupted());
                                        if (batchOpId == 25) {
                                            g_driveOpen = g_copier.GetDriveRef().IsOpen();
                                            if (g_driveOpen && g_workDir.empty()) g_workDir = GetWorkingDirectory();
                                        }
                                        stepsRun = i + 1;
                                        if (stepStatus != 0) {
                                            stopStatus = stepStatus;
                                            batchEnd = CompletionOutcome(stepStatus, g_interrupt.IsInterrupted()) == 2
                                                ? BatchEnd::Cancelled
                                                : BatchEnd::StepFailed;
                                            break;
                                        }
                                    }
                                    if (g_interrupt.IsInterrupted() && !HasRecordedDisc(stopStatus)) batchEnd = BatchEnd::Cancelled;
                                    GuiWorker::SetOutcome(batchEnd == BatchEnd::Completed ? 0 :
                                        (batchEnd == BatchEnd::Cancelled ? 2 : stopStatus));
                                    Console::Info("\n");
                                    if (batchEnd == BatchEnd::Completed) {
                                        Console::Success("Batch complete.\n");
                                    } else {
                                        std::string msg = std::to_string(stepsRun) + " of " +
                                            std::to_string(choices.size()) +
                                            " steps ran; the rest were skipped.\n";
                                        if (batchEnd == BatchEnd::Cancelled)
                                            Console::Warning(("Batch cancelled — " + msg).c_str());
                                        else if (HasRecordedDisc(stopStatus))
                                            Console::Warning(("Batch stopped after disc readback. " + msg).c_str());
                                        else if (batchEnd == BatchEnd::StepFailed)
                                            Console::Error(("Batch stopped after a failed step — " + msg).c_str());
                                        else
                                            Console::Error(("Batch stopped — " + msg).c_str());
                                    }
                                }, [hWndCopy](uint64_t id, int outcome) {
                                    NotifyCompletion(hWndCopy, id, outcome);
                                });
                            if (!started) {
                                SetMenuButtonsEnabled(true);
                            }
                        }
                    }
                    else
                    {
                        if (GuiWorker::IsRunning())
                        {
                            AppendInfoText(hInfoEdit,
                                L"(Another operation is already running. Click "
                                L"'Clear info box' to request cancellation.)\r\n");
                        }
                        else
                        {
                            WCHAR line[256];
                            wsprintfW(line, L"\r\n>>> %s\r\n",
                                     CommandLabels[commandIndex]);
                            AppendInfoText(hInfoEdit, line);
                            AccessibleAnnounce::Announce(
                                std::wstring(L"Started: ") + CommandLabels[commandIndex]);

                            HWND hWndCopy = hWnd;
                            int choice = ButtonToMenuChoice(commandIndex);
                            bool needsPrescan = ButtonNeedsPrescan(commandIndex);
                            bool needsAudioDisc = ButtonNeedsAudioDisc(commandIndex);
                            bool needsDrive = ButtonNeedsDrive(commandIndex);
                            bool disablesMenu = ButtonDisablesMenu(commandIndex);
                            // Help and Check for updates leave command buttons enabled,
                            // but option changes are rejected while any worker runs.
                            // Lock the checkbox too; completion/start failure restores it.
                            EnableWindow(GetDlgItem(hWnd, IDC_DISABLE_ISRC), FALSE);
                            // Disable every menu button except Cancel for the
                            // duration of the workflow. Re-enabled in WM_APP_WORKER_DONE.
                            if (disablesMenu) SetMenuButtonsEnabled(false);
                            // Drive open + TOC read run on the worker so the UI stays
                            // responsive even if WaitForDisc polls for the full timeout.
                            bool started = GuiWorker::RunAsync(
                                [hWndCopy, choice, needsPrescan, needsAudioDisc, needsDrive]() {
                                    if (!needsDrive) {
                                        // Help / Check-updates: no drive interaction.
                                        GuiWorker::SetOutcome(DispatchMenuChoice(g_copier, g_disc, g_workDir,
                                                           g_audioDrive, g_hasTOC, choice));
                                        return;
                                    }

                                    // Rescan disc (op id 25) already does a full drive
                                    // scan, drive selection, open, TOC read and
                                    // AccurateRip lookup — exactly what EnsureDriveOpen
                                    // does on a first open. Routing it through
                                    // EnsureDriveOpen first scanned/selected/opened the
                                    // drive and hit AccurateRip a second time, so the
                                    // disc appeared to rescan twice. Let the rescan be
                                    // the sole open, then mirror EnsureDriveOpen's
                                    // post-open state (g_driveOpen/g_workDir) so later
                                    // ops don't trigger another open-time scan — the
                                    // rescan can't touch these GUI-local globals itself.
                                    if (choice == 25) {
                                        GuiWorker::SetOutcome(DispatchMenuChoice(g_copier, g_disc, g_workDir,
                                                           g_audioDrive, g_hasTOC, choice));
                                        if (g_audioDrive) {
                                            g_driveOpen = g_copier.GetDriveRef().IsOpen();
                                            if (g_workDir.empty()) g_workDir = GetWorkingDirectory();
                                        }
                                        return;
                                    }

                                    bool freshlyScanned = false;
                                    // File-based writing and erase need a drive, not a source-disc
                                    // TOC.  On a blank destination a TOC read necessarily fails;
                                    // treating that as a non-fresh open caused the same drive to be
                                    // announced once here and once again below.
                                    const bool readTocOnOpen = needsAudioDisc;
                                    ScopedBalanceRefresh balanceRefresh(g_copier.GetDriveRef(), choice);
                                    if (EnsureDriveOpen(hWndCopy, &freshlyScanned, needsAudioDisc, readTocOnOpen)) {
                                        // Bail if cancellation was requested (Cancel button or
                                        // window close) during the drive-open + TOC/pregap scan,
                                        // rather than pressing on into the prescan and workflow.
                                        if (g_interrupt.IsInterrupted()) return;
                                        // For asterisked operations, re-run the TOC + pregap
                                        // probe so the workflow sees fresh data — unless
                                        // EnsureDriveOpen just did it.
                                        //
                                        // Every asterisked op that reads from the source disc
                                        // (Copy disc, Rip tracks, Recovery rip, and all the
                                        // quality scans / disc-info probes) re-offers the drive
                                        // selector — when more than one drive holds an audio CD —
                                        // and then does a full close/reopen refresh, so a disc in
                                        // a *different* drive than the one opened first is picked
                                        // up. The lighter Prescan() can't see past a stale handle
                                        // or switch drives.
                                        //
                                        if (needsPrescan && !freshlyScanned) {
                                            if (!ReselectSourceDriveIfMultiple() || !RefreshDisc()) return;
                                            if (g_interrupt.IsInterrupted()) return;
                                        }
                                        // A fresh open announced the hardware before its TOC/
                                        // pregap scan. Reused handles still need a per-item line.
                                        if (!freshlyScanned)
                                            PrintDriveIdentity(g_audioDrive);
                                        GuiWorker::SetOutcome(DispatchMenuChoice(g_copier, g_disc, g_workDir,
                                                           g_audioDrive, g_hasTOC, choice));
                                    }
                                }, [hWndCopy](uint64_t id, int outcome) {
                                    NotifyCompletion(hWndCopy, id, outcome);
                                });
                            if (!started) {
                                // Couldn't claim the worker (shouldn't happen on the
                                // UI thread, but recover so we don't strand the UI).
                                SetMenuButtonsEnabled(true);
                            }
                        }
                    }
                }
                break;
            case IDM_TOGGLE_ACCESSIBLE:
                ApplyAccessibleMode(hWnd, !IsAccessibleMode(), /*focusEdit=*/true);
                break;
            case IDM_THEME_GRAPHITE:
                ApplyThemeFromMenu(hWnd, ThemeId::Graphite);
                break;
            case IDM_THEME_CATPPUCCIN:
                ApplyThemeFromMenu(hWnd, ThemeId::CatppuccinFrappe);
                break;
            case IDM_THEME_NORD:
                ApplyThemeFromMenu(hWnd, ThemeId::Nord);
                break;
            case IDM_THEME_ARCDARK:
                ApplyThemeFromMenu(hWnd, ThemeId::ArcDark);
                break;
            case IDM_THEME_APPLELIGHT:
                ApplyThemeFromMenu(hWnd, ThemeId::AppleLight);
                break;
            case IDM_THEME_RESET:
                ResetThemeFromMenu(hWnd);
                break;
            case IDM_ABOUT:
                DialogBox(hInst, MAKEINTRESOURCE(IDD_ABOUTBOX), hWnd, About);
                break;
            case IDM_EXIT:
                RequestCleanShutdown(hWnd);
                break;
            default:
                return DefWindowProc(hWnd, message, wParam, lParam);
            }
        }
        break;
    case WM_PAINT:
        {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hWnd, &ps);

            // Double-buffer: GDI+ background paint is expensive (antialias,
            // bicubic, ClearType, gradient brushes, DrawTechAccents loops).
            // Rendering straight to the screen DC produces a visible
            // top-to-bottom sweep on each repaint. Paint into a memory DC
            // sized to the dirty rect and BitBlt once.
            RECT clientRc;
            GetClientRect(hWnd, &clientRc);
            const int bufWidth  = max(1, clientRc.right - clientRc.left);
            const int bufHeight = max(1, clientRc.bottom - clientRc.top);

            HDC memDC = CreateCompatibleDC(hdc);
            HBITMAP memBmp = CreateCompatibleBitmap(hdc, bufWidth, bufHeight);
            if (memDC && memBmp)
            {
                HBITMAP oldBmp = (HBITMAP)SelectObject(memDC, memBmp);
                DrawMainBackground(hWnd, memDC);
                BitBlt(hdc, 0, 0, bufWidth, bufHeight, memDC, 0, 0, SRCCOPY);
                SelectObject(memDC, oldBmp);
            }
            else
            {
                DrawMainBackground(hWnd, hdc);
            }

            if (memBmp) DeleteObject(memBmp);
            if (memDC)  DeleteDC(memDC);

            EndPaint(hWnd, &ps);
        }
        break;
    case WM_APP_DRAIN_OUTPUT:
        GuiSink::DrainOutputQueue();
        return 0;
    case WM_APP_WORKER_DONE:
    {
        CompletedJob completed;
        {
            std::lock_guard<std::mutex> lock(g_completionMutex);
            completed = g_completed;
            g_completed = {};
        }
        if (!completed.id || completed.id != GuiWorker::CurrentJobId()) return 0;
        GuiSink::DrainOutputQueue();
        GuiWorker::ReapIfDone();
        if (g_isClosing) {
            DestroyWindow(hWnd);
            return 0;
        }
        SetMenuButtonsEnabled(true);
        if (completed.outcome == 0) ShowCompletedSurfaceMap(hWnd);
        AccessibleAnnounce::Announce(completed.outcome == 0 ? L"Operation completed." :
            completed.outcome == 2 ? L"Operation cancelled." :
            completed.outcome == 3 ? L"Disc recorded with verification differences." :
            completed.outcome == 4 ? L"Disc recorded. Verification inconclusive." :
            completed.outcome == 5 ? L"Disc recorded. CUE layout and compared audio match. SAO regenerated subchannels." :
            L"Operation failed or incomplete. See the output.");
        return 0;
    }
    case WM_TIMER:
        if (wParam == kWorkerPoll) {
            GuiSink::DrainOutputQueue();
            SendMessageW(hWnd, WM_APP_WORKER_DONE, 0, 0);
            return 0;
        }
        if (wParam == kDeferredExitTimer) {
            KillTimer(hWnd, kDeferredExitTimer);
            RequestCleanShutdown(hWnd);
            return 0;
        }
        break;
    case WM_CLOSE:
        RequestCleanShutdown(hWnd);
        return 0;
    case WM_DESTROY:
    {
        g_isClosing = true;
        // Invalidate cross-thread references FIRST so the worker's final output
        // calls become no-ops and can't block on (or touch) the UI thread while
        // we wait for it just below.
        GuiInput::SetOwnerWindow(nullptr);
        GuiSink::SetDrainTarget(nullptr, 0);
        GuiSink::SetProgressWindows(nullptr, nullptr);
        GuiSink::SetOutputWindow(nullptr);

        // Then stop the worker and WAIT for it to actually exit before this
        // returns. The worker reads/writes g_disc and g_copier — static globals
        // destroyed during CRT teardown after wWinMain returns — plus GuiSink /
        // InterruptHandler statics. The old path DETACHED it, so a prescan still
        // in flight kept touching g_disc.tracks as static destruction freed it:
        // a write-access violation on a freed vector. Joining makes teardown
        // ordered; the worker honours the cancel flag at its next checkpoint.
        constexpr int SHUTDOWN_JOIN_TIMEOUT_MS = 5000;
        if (GuiWorker::IsRunning()) {
            GuiWorker::RequestCancel();
            if (!GuiWorker::WaitAndJoin(SHUTDOWN_JOIN_TIMEOUT_MS)) {
                // Worker won't stop in time (e.g. a wedged SCSI call or an open
                // modal prompt). Force-exit now: skipping static destruction
                // means the still-running worker can't fault on freed globals,
                // and the OS reclaims everything. Safer than detaching into a
                // use-after-free.
                TerminateProcess(GetCurrentProcess(), 0);
            }
        }
        else {
            GuiWorker::ReapIfDone();   // join an already-finished worker
        }

        GuiInput::Shutdown();
        UiSound::Shutdown();
        GuiSink::UninstallStreamRedirect();
        AccessibleAnnounce::Shutdown();
        PostQuitMessage(0);
        break;
    }
    default:
        return DefWindowProc(hWnd, message, wParam, lParam);
    }
    return 0;
}

static void RequestCleanShutdown(HWND hWnd) {
    if (g_isClosing) return;
    g_isClosing = true;

    if (GuiWorker::IsRunning()) {
        GuiWorker::RequestCancel();
        SetWindowTextW(hWnd, L"OptiScan - waiting for the operation to stop");
        return;
    }
    GuiWorker::ReapIfDone();
    DestroyWindow(hWnd);
}

// Message handler for about box.
INT_PTR CALLBACK About(HWND hDlg, UINT message, WPARAM wParam, LPARAM lParam)
{
    UNREFERENCED_PARAMETER(lParam);
    switch (message)
    {
    case WM_INITDIALOG:
        return (INT_PTR)TRUE;

    case WM_COMMAND:
        if (LOWORD(wParam) == IDOK || LOWORD(wParam) == IDCANCEL)
        {
            EndDialog(hDlg, LOWORD(wParam));
            return (INT_PTR)TRUE;
        }
        break;
    }
    return (INT_PTR)FALSE;
}
