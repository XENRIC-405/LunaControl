// LunaControl v2.11.0 - side panel utility for Lenovo Legion Go (first gen).
// Native Win32, single exe. Dark panel docked to the right edge.
// Ctrl+Alt+C show/hide, Esc hide, Ctrl+Alt+Q quit.
//
// Firmware access via Lenovo WMI (ROOT\WMI), proven on the device:
//   LENOVO_GAMEZONE_DATA  Get/SetSmartFanMode (1 Quiet, 2 Balanced,
//                         3 Performance, 255 Custom)
//   LENOVO_OTHER_METHOD   Get/SetFeatureValue (IDs + value, VT_I4)
//   LENOVO_FAN_METHOD     Fan_Get_Table / Fan_Set_Table (fan curve).
//                         Get returns 10 percents (uint32 array); Set
//                         declares uint8 array but rejected it with
//                         WBEM_E_INVALID_PARAMETER on the device, so
//                         ApplyFanCurve probes format variants and
//                         trusts only a matching readback.
//
// CRITICAL RULE (proven by write tests v0.3/v0.4): writing SPL alone is
// reverted by the firmware/Legion Space within 2-4 seconds. Writing all
// three limits (SPL+SPPT+FPPT) together after switching to Custom mode
// holds. ApplyLimits() below therefore ALWAYS writes all three.

#define WIN32_LEAN_AND_MEAN
#define UNICODE
#define _UNICODE
#include <winsock2.h>
#include <windows.h>
#include <iphlpapi.h>
#include <icmpapi.h>
#include <windowsx.h>
#include <shellapi.h>
#include <shlobj.h>
#include <commctrl.h>
#include <commdlg.h>
#include <wbemidl.h>
#include <oleauto.h>
#include <powrprof.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <wlanapi.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <devpkey.h>
#include <roapi.h>
#include <wininet.h>
#include <winstring.h>
#include <tlhelp32.h>
#include <dwmapi.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdarg>
#include <ctime>
#include <string>
#include <vector>
#include <array>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <evntrace.h>
#include <evntcons.h>
#include <map>
#include <deque>

#pragma comment(lib, "comctl32.lib")

// ---------- constants ----------
static const unsigned long ID_SPL_CUSTOM  = 0x0102FF00; // 5..30 W
static const unsigned long ID_SPPT_CUSTOM = 0x0101FF00; // 5..35 W
static const unsigned long ID_FPPT_CUSTOM = 0x0103FF00; // 5..41 W
static const unsigned long ID_FAN_RPM     = 0x04030001;
static const unsigned long ID_VR_TEMP     = 0x05010000;
static const unsigned long ID_CPU_TEMP    = 0x05040000;
static const unsigned long ID_GPU_TEMP    = 0x05080000;

static const long MODE_QUIET = 1, MODE_BALANCED = 2, MODE_PERF = 3, MODE_CUSTOM = 255;

// Power scheme GUIDs (verified by diagnostic read on the device).
static const GUID SUB_PROCESSOR = {0x54533251,0x82be,0x4824,{0x96,0xc1,0x47,0xb6,0x0b,0x74,0x0d,0x00}};
static const GUID GUID_PERFEPP  = {0x36687f9e,0xe3a5,0x4dbf,{0xb1,0xdc,0x15,0xeb,0x38,0x1c,0x68,0x63}};
static const GUID GUID_BOOST    = {0xbe337238,0x0d82,0x4146,{0xa9,0x60,0x4f,0x37,0x49,0xd4,0x70,0xc7}};
// v2.0.0 core parking (CPMINCORES/CPMAXCORES, % unparked logical
// processors; same power-scheme mechanism GoTweaks uses).
static const GUID GUID_CPMIN = {0x0cc5b647,0xc1df,0x4637,{0x89,0x1a,0xde,0xc3,0x5c,0x31,0x85,0x83}};
static const GUID GUID_CPMAX = {0xea062031,0x0e34,0x4ff1,{0x9b,0x6d,0xeb,0x10,0x59,0x33,0x40,0x28}};

// ---------- logging ----------
static FILE* g_log = nullptr;
static SRWLOCK g_logLock = SRWLOCK_INIT;
static std::wstring ExePath() {
    wchar_t buf[MAX_PATH]; GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return buf;
}
static std::wstring ExeDir() {
    std::wstring p = ExePath();
    size_t pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? L"." : p.substr(0, pos);
}

// ---------- i18n (v1.5): RU/EN string table ----------
// Russian literal is the key; T() returns English when g_lang==1.
// Controls created via MkStatic/MkButton/MkCheck register their
// Russian text so ApplyLanguage() can relabel them live.
static int g_lang = 1; // 0 = Russian, 1 = English ([ui] lang, default en since v2.1.0)
struct StrPair { const wchar_t* ru; const wchar_t* en; };
static const StrPair STR_TABLE[] = {
    {L"Экспорт настроек", L"Export settings"},
    {L"Импорт настроек", L"Import settings"},
    {L"Проверить обновления", L"Check for updates"},
    {L"Проверять обновления при запуске", L"Check for updates on startup"},
    {L"Открыть страницу релиза", L"Open release page"},
    {L"Открываю страницу релиза…", L"Opening release page…"},
    {L"Скачать и обновить", L"Download and update"},
    {L"Скачиваю обновление %s: %d%%", L"Downloading update %s: %d%%"},
    {L"Проверяю обновление и готовлю перезапуск…", L"Verifying update and preparing restart…"},
    {L"Обновление готово — перезапускаю LunaControl…", L"Update ready — restarting LunaControl…"},
    {L"Обновление не удалось — текущая версия не тронута, см. лог", L"Update failed — current version untouched, see log"},
    {L"В релизе нет подходящего архива обновления — открой страницу релиза", L"No suitable update archive in the release — open the release page"},
    {L"Скачать и установить %s?\n\nLunaControl перезапустится. Настройки в lunacontrol.ini не перезаписываются.", L"Download and install %s?\n\nLunaControl will restart. Settings in lunacontrol.ini are not overwritten."},
    {L"Обратная связь", L"Feedback"},
    {L"Нашёл программу не на GitHub? Вопросы, ошибки и идеи — пиши разработчику", L"Found the program elsewhere? Questions, bugs and ideas — message the developer"},
    {L"Telegram разработчика", L"Developer on Telegram"},
    {L"GitHub проекта", L"Project on GitHub"},
    {L"Открываю Telegram разработчика…", L"Opening developer Telegram…"},
    {L"Открываю GitHub проекта…", L"Opening project GitHub…"},
    {L"Настройки экспортированы в один файл", L"Settings exported to a single file"},
    {L"Экспорт настроек не удался — см. лог", L"Settings export failed — see log"},
    {L"Настройки импортированы и применены", L"Settings imported and applied"},
    {L"Импорт настроек не удался — см. лог", L"Settings import failed — see log"},
    {L"Проверяю обновления…", L"Checking for updates…"},
    {L"Репозиторий обновлений не задан (lunacontrol.ini [update] repo=owner/name)", L"Update repository not set (lunacontrol.ini [update] repo=owner/name)"},
    {L"Установлена последняя версия", L"You have the latest version"},
    {L"Доступна новая версия: %s", L"New version available: %s"},
    {L"Проверка обновлений не удалась — см. лог", L"Update check failed — see log"},
    {L"GitHub временно ограничил проверки обновлений (лимит запросов), попробуйте позже", L"GitHub temporarily rate-limited update checks, try again later"},
    {L"GitHub ограничил проверки обновлений; доступна новая версия: %s — скачивание позже или со страницы релиза", L"GitHub rate-limited update checks; new version available: %s — download later or from the release page"},
    {L"Сначала проверь обновления", L"Check for updates first"},
    {L"Открыть панель", L"Open panel"},
    {L"Оверлей вкл/выкл", L"Overlay on/off"},
    {L"Выход", L"Exit"},
    {L"    Батарея ", L"    Battery "},
    {L"Сохранить настройки", L"Save settings"},
    {L"Настроить LunaControl автоматически", L"Auto-configure LunaControl"},
    {L"Приводит основные функции к значениям по умолчанию; Bluetooth и Wi-Fi не трогает", L"Sets the main functions to their defaults; leaves Bluetooth and Wi-Fi alone"},
    {L"Свой", L"Built-in"},
    {L"Авто", L"Auto"},
    {L"[Датчики: нет данных — ADLX недоступен]", L"[Sensors: no data — ADLX unavailable]"},
    {L"Источник кадров", L"Frame source"},
    {L"Источник кадров: свой (ETW)", L"Frame source: built-in (ETW)"},
    {L"Источник кадров: RTSS", L"Frame source: RTSS"},
    {L"Источник кадров: авто (свой, при недоступности RTSS)", L"Frame source: auto (built-in, RTSS if unavailable)"},
    {L"[Кадры: нет данных — ETW недоступен]", L"[Frames: no data — ETW unavailable]"},
    {L"Стиль", L"Style"},
    {L"Классический", L"Classic"},
    {L"Стиль оверлея: классический", L"Overlay style: Classic"},
    {L"Стиль оверлея: Steam Deck", L"Overlay style: Steam Deck"},
    {L"классический", L"Classic"},
    {L"Оверлей: %s · стиль %s · Ctrl+Alt+O — сверху → слева → выключен", L"Overlay: %s · style %s · Ctrl+Alt+O — top → left → off"},
    {L"Оверлей: %s · стиль %s · Ctrl+Alt+O — сверху ↔ выключен", L"Overlay: %s · style %s · Ctrl+Alt+O — top ↔ off"},
    {L"RSR (Radeon Super Resolution)", L"RSR (Radeon Super Resolution)"},
    {L"Резкость RSR", L"RSR sharpness"},
    {L"Откройте AMD Adrenalin и включите GPU Scaling", L"Open AMD Adrenalin and enable GPU Scaling"},
    {L"Для RSR нужен включённый GPU Scaling в AMD Adrenalin", L"RSR needs GPU Scaling enabled in AMD Adrenalin"},
    {L"Для RSR нужен GPU Scaling в AMD Adrenalin. RSR из панели глобальный: профиль игры («Компьютерные игры») перекрывает его. В exclusive fullscreen игра сворачивается при открытии панели.", L"RSR needs GPU Scaling in AMD Adrenalin. Panel RSR is global: a per-game Adrenalin profile (Gaming) overrides it. In exclusive fullscreen the game minimises when the panel opens."},
    {L"Откройте AMD Adrenalin и включите GPU Scaling. RSR из панели глобальный: профиль игры («Компьютерные игры») перекрывает его. В exclusive fullscreen игра сворачивается при открытии панели.", L"Open AMD Adrenalin and enable GPU Scaling. Panel RSR is global: a per-game Adrenalin profile (Gaming) overrides it. In exclusive fullscreen the game minimises when the panel opens."},
    {L"Exclusive fullscreen: игра свёрнута. Безрамочный режим — панель поверх игры, но RSR профиля может мигать; без мигания надёжнее FSR игры.", L"Exclusive fullscreen: the game is minimised. Borderless mode puts the panel over the game, but profile RSR may flicker; the game's FSR is more reliable without flicker."},
    {L"RSR включён", L"RSR on"},
    {L"RSR выключен", L"RSR off"},
    {L"Резкость RSR: %d", L"RSR sharpness: %d"},
    {L"RSR включён, резкость: %d", L"RSR on, sharpness: %d"},
    {L"RIS (Radeon Image Sharpening)", L"RIS (Radeon Image Sharpening)"},
    {L"Резкость RIS", L"RIS sharpness"},
    {L"RIS недоступен в драйвере AMD", L"RIS is unavailable in the AMD driver"},
    {L"RIS включён", L"RIS on"},
    {L"RIS выключен", L"RIS off"},
    {L"Резкость RIS: %d", L"RIS sharpness: %d"},
    {L"RIS включён, резкость: %d", L"RIS on, sharpness: %d"},
    {L"Драйвер отклонил RIS — см. лог", L"The driver rejected RIS — see log"},
    {L"Выключен", L"Off"},
    {L"Что нового", L"What's new"},
    {L"Что нового: %s", L"What's new: %s"},
    {L"Закрыть", L"Close"},
    {L"Список изменений недоступен — сначала проверь обновления", L"Changelog unavailable — check for updates first"},
    {L"Обновление установлено: %s — нажми «Что нового»", L"Update installed: %s — press What's new"},
    {L"Список изменений для %s пуст", L"Changelog for %s is empty"},
    {L"Запись ждёт кадры FPS", L"Recording waits for FPS frames"},
    {L"Автонастройка: основные функции приведены к значениям по умолчанию", L"Auto-setup: main functions set to defaults"},
    {L"Автонастройка: готово, но шагов с ошибкой: %d — см. лог", L"Auto-setup: done, but %d step(s) failed — see log"},
    {L"Автонастройка остановлена: %s — см. лог", L"Auto-setup stopped: %s — see log"},
    {L"автозапуск", L"autostart"},
    {L"снимок настроек", L"settings snapshot"},
    {L"Автозапуск был отключён в Windows — включён обратно", L"Autostart was disabled in Windows — re-enabled"},
    {L"Путь автозапуска исправлен на текущую папку", L"Autostart path fixed to the current folder"},
    {L"Настройки сохранены — восстановятся при следующем запуске", L"Settings saved — will be restored on next launch"},
    {L"Сохранённые настройки", L"Saved settings"},
    {L"Сохраняет все текущие настройки; при запуске программы они применятся сами", L"Saves all current settings; they will be applied automatically on startup"},
    {L" об/мин", L" rpm"},
    {L"RTSS: уже устанавливается…", L"RTSS: installation already in progress…"},
    {L"%d Вт", L"%d W"},
    {L"%s применён полностью (%d шагов)", L"%s applied fully (%d steps)"},
    {L"%s применён частично: %d ок, %d не удалось — см. лог", L"%s applied partially: %d ok, %d failed — see log"},
    {L". Осторожно: низкая скорость на высокой температуре", L". Careful: low speed at high temperature"},
    {L". Учти: кривая действует в режиме Custom", L". Note: the curve applies in Custom mode"},
    {L"144 Гц", L"144 Hz"},
    {L"60 Гц", L"60 Hz"},
    {L"Bluetooth включён", L"Bluetooth on"},
    {L"Bluetooth выключен", L"Bluetooth off"},
    {L"Bluetooth выключен. Если после перезагрузки он пропадёт, включи его в Диспетчере устройств (скрытые устройства)", L"Bluetooth off. If it disappears after a reboot, re-enable it in Device Manager (hidden devices)"},
    {L"Bluetooth восстановлен при запуске", L"Bluetooth recovered on startup"},
    {L"CPU Boost включён", L"CPU Boost on"},
    {L"CPU Boost выключен", L"CPU Boost off"},
    {L"Ctrl+Alt+C — показать/скрыть · Esc — скрыть · Ctrl+Alt+Q — выход", L"Ctrl+Alt+C — show/hide · Esc — hide · Ctrl+Alt+Q — quit"},
    {L"Ctrl+Alt+O занята другой программой — ", L"Ctrl+Alt+O is taken by another program — "},
    {L"Custom: SPL %d / SPPT %d / FPPT %d Вт — применено", L"Custom: SPL %d / SPPT %d / FPPT %d W — applied"},
    {L"D-pad вверх", L"D-pad up"},
    {L"D-pad влево", L"D-pad left"},
    {L"D-pad вниз", L"D-pad down"},
    {L"D-pad вправо", L"D-pad right"},
    {L"EPP = %d применён (0 = CPU, 100 = GPU)", L"EPP = %d applied (0 = CPU, 100 = GPU)"},
    {L"FPS выкл", L"FPS off"},
    {L"L3 (клик лев. стика)", L"L3 (left stick click)"},
    {L"R3 (клик прав. стика)", L"R3 (right stick click)"},
    {L"RTSS не найден — лимит FPS недоступен", L"RTSS not found — FPS limit unavailable"},
    {L"RTSS не найден — лимит недоступен", L"RTSS not found — limit unavailable"},
    {L"SetFanCooling отклонён (0x%08lX) — см. лог", L"SetFanCooling rejected (0x%08lX) — see log"},
    {L"Wi-Fi включён", L"Wi-Fi on"},
    {L"Wi-Fi выключен", L"Wi-Fi off"},
    {L"Wi-Fi: не удалось переключить — см. лог", L"Wi-Fi: failed to switch — see log"},
    {L"Windows не даёт переключить Bluetooth из программы", L"Windows does not allow switching Bluetooth from an app"},
    {L"[RTSS не запущен]", L"[RTSS not running]"},
    {L"Автозапуск включён", L"Autostart on"},
    {L"Автозапуск выключен", L"Autostart off"},
    {L"Автозапуск с Windows", L"Autostart with Windows"},
    {L"Батарея %d%% (%s) · здоровье %d%% (%lu/%lu мВт·ч) · циклов %d", L"Battery %d%% (%s) · health %d%% (%lu/%lu mWh) · cycles %d"},
    {L"Батарея %d%% (%s) · здоровье недоступно", L"Battery %d%% (%s) · health unavailable"},
    {L"Батарея: --", L"Battery: --"},
    {L"Батарея: нет данных", L"Battery: no data"},
    {L"~%d ч %02d мин", L"~%dh %02dm"},
    {L"~%d мин", L"~%d min"},
    {L"до полной %s", L"to full %s"},
    {L"Осталось %.1f Вт·ч · разряд %.1f Вт · %s", L"Remaining %.1f Wh · discharge %.1f W · %s"},
    {L"Осталось %.1f Вт·ч · заряд %.1f Вт · до полной %s", L"Remaining %.1f Wh · charge %.1f W · to full %s"},
    {L"Осталось %.1f Вт·ч · от сети", L"Remaining %.1f Wh · on AC power"},
    {L"Осталось %.1f Вт·ч · оценка —", L"Remaining %.1f Wh · estimate —"},
    {L"Без звука (Mute)", L"Mute"},
    {L"Белый", L"White"},
    {L"Бирюзовая", L"Teal"},
    {L"Блок %s %s", L"Block %s %s"},
    {L"Вернуть как было (при запуске)", L"Restore startup state"},
    {L"Вибрация геймпада применена", L"Gamepad vibration applied"},
    {L"Вибрация тачпада применена", L"Touchpad vibration applied"},
    {L"Вибрация тачпада", L"Touchpad vibration"},
    {L"Вибрация", L"Vibration"},
    {L"Включаю Bluetooth…", L"Turning Bluetooth on…"},
    {L"Включаю Wi-Fi…", L"Turning Wi-Fi on…"},
    {L"Включаю полную скорость кулера…", L"Turning full fan speed on…"},
    {L"Внешний вид", L"Appearance"},
    {L"Все кнопки сброшены по умолчанию", L"All buttons reset to defaults"},
    {L"Встроенный оверлей: --", L"Built-in overlay: --"},
    {L"Выкл", L"Off"},
    {L"Выключаю Bluetooth…", L"Turning Bluetooth off…"},
    {L"Выключаю Wi-Fi…", L"Turning Wi-Fi off…"},
    {L"Выключаю полную скорость кулера…", L"Turning full fan speed off…"},
    {L"Геймпад не найден — вибрация не применена", L"Gamepad not found — vibration not applied"},
    {L"Геймпад не найден — вибрация тачпада не применена", L"Gamepad not found — touchpad vibration not applied"},
    {L"Геймпад не найден — мёртвая зона не применена", L"Gamepad not found — dead zone not applied"},
    {L"Геймпад не найден — переназначение не применено", L"Gamepad not found — remap not applied"},
    {L"Геймпад не найден — подсветка не применена", L"Gamepad not found — lighting not applied"},
    {L"Геймпад не найден — тачпад не изменён", L"Gamepad not found — touchpad not changed"},
    {L"Геймпад", L"Gamepad"},
    {L"Герцовка: %d Гц (%d×%d)", L"Refresh rate: %d Hz (%d×%d)"},
    {L"Гибернация не удалась — подробности в логе", L"Hibernation failed — details in log"},
    {L"Гибернация отключена в Windows (нет файла гибернации)", L"Hibernation is disabled in Windows (no hibernation file)"},
    {L"Гибернация", L"Hibernate"},
    {L"Готово", L"Ready"},
    {L"График", L"Graph"},
    {L"Графит", L"Graphite"},
    {L"Громкость", L"Volume"},
    {L"Динамика", L"Dynamic"},
    {L"Диспетчер задач", L"Task Manager"},
    {L"Завершение этой задачи запрещено", L"Ending this task is not allowed"},
    {L"Завершить «%s» (PID %lu)? Нажми ещё раз в течение 5 с", L"End “%s” (PID %lu)? Press again within 5 s"},
    {L"Завершить задачу", L"End task"},
    {L"Заводская", L"Factory"},
    {L"Закрыть окно", L"Close window"},
    {L"Звук включён", L"Sound on"},
    {L"Звук выключен (Mute)", L"Sound off (Mute)"},
    {L"Зелёная", L"Green"},
    {L"Зелёный", L"Green"},
    {L"Клавиатура", L"Keyboard"},
    {L"Клавиатура закрыта", L"Keyboard closed"},
    {L"Клавиатура открыта", L"Keyboard opened"},
    {L"Клавиша Enter", L"Key Enter"},
    {L"Клавиша Esc", L"Key Esc"},
    {L"Клавиша Space", L"Key Space"},
    {L"Клавиша Tab", L"Key Tab"},
    {L"Классика", L"Classic"},
    {L"Кнопки Legion L / Legion R", L"Legion L / Legion R buttons"},
    {L"Legion L (длинное)", L"Legion L (long)"},
    {L"Legion R (длинное)", L"Legion R (long)"},
    {L"Legion %s (длинное) → %s", L"Legion %s (long) → %s"},
    {L"Короткое нажатие — при отпускании, удержание 0,6 с — длинное действие. Работают без Legion Space, пока запущена LunaControl.",
     L"Short press fires on release, holding 0.6 s fires the long action. They work without Legion Space while LunaControl is running."},
    {L"Контроллеры не найдены (HID) — настройки применятся при подключении", L"Controllers not found (HID) — settings will apply when connected"},
    {L"Контроллеры подключены · батарея L %d%% / R %d%% · прошивка %hs", L"Controllers connected · battery L %d%% / R %d%% · firmware %hs"},
    {L"Контроллеры подключены · батарея L %d%% / R %d%%", L"Controllers connected · battery L %d%% / R %d%%"},
    {L"Контроллеры: --", L"Controllers: --"},
    {L"Контроллеры подключены (HID) · батарея L %d%% / R %d%%", L"Controllers connected (HID) · battery L %d%% / R %d%%"},
    {L"Контроллеры подключены (HID)", L"Controllers connected (HID)"},
    {L"Контроллеры подключены · батарея L %d%% / R %d%% · режим клавиатуры/мыши", L"Controllers connected · battery L %d%% / R %d%% · keyboard/mouse mode"},
    {L"Контроллеры подключены · режим клавиатуры/мыши (стик-навигация недоступна)", L"Controllers connected · keyboard/mouse mode (stick navigation unavailable)"},
    {L"Контроллеры видны как XInput, HID-интерфейс недоступен", L"Controllers visible via XInput, HID interface unavailable"},
    {L"Красная", L"Red"},
    {L"Красный", L"Red"},
    {L"Кривая кулера применена", L"Fan curve applied"},
    {L"Кривая пишется упакованной таблицей прошивки (Method 6)", L"Curve is written as a packed firmware table (Method 6)"},
    {L"Кривая сброшена к исходной — нажми «Применить кривую»", L"Curve reset to the original — press “Apply curve”"},
    {L"Кривая уже такая — записывать нечего", L"Curve is already the same — nothing to write"},
    {L"Кулер ", L"Fan "},
    {L"Кулер --    Батарея --", L"Fan --    Battery --"},
    {L"Кулер — кривая (%)", L"Fan — curve (%)"},
    {L"Лев. стик", L"Left stick"},
    {L"Лимит FPS (RTSS)", L"FPS limit (RTSS)"},
    {L"Лимит FPS выключен", L"FPS limit off"},
    {L"Лимит FPS не применился (прочитано %d) — см. лог", L"FPS limit did not apply (read %d) — see log"},
    {L"Лимит FPS: %d", L"FPS limit: %d"},
    {L"Лимиты режима (Вт)", L"Mode limits (W)"},
    {L"Макс", L"Max"},
    {L"Микрофон включён", L"Microphone on"},
    {L"Микрофон выключен (Mute)", L"Microphone off (Mute)"},
    {L"Микрофон выключен", L"Microphone muted"},
    {L"Минимум", L"Minimum"},
    {L"Монохром", L"Mono"},
    {L"Мышь", L"Mouse"},
    {L"Мышь: левая кнопка", L"Mouse: left button"},
    {L"Мышь: правая кнопка", L"Mouse: right button"},
    {L"Мышь: средняя кнопка", L"Mouse: middle button"},
    {L"Мёртвая зона лев. стика", L"Left stick dead zone"},
    {L"Мёртвая зона прав. стика", L"Right stick dead zone"},
    {L"Нажми ещё раз, чтобы сбросить все кнопки", L"Press again to reset all buttons"},
    {L"Нажми ещё раз, чтобы удалить Профиль %d", L"Press again to delete Profile %d"},
    {L"Не удалось начать загрузку — см. лог", L"Could not start download — see log"},
    {L"Не удалось удалить Профиль %d — см. лог", L"Could not delete Profile %d — see log"},
    {L"Неон", L"Neon"},
    {L"Нет активного окна для завершения задачи", L"No active window to end the task of"},
    {L"Ничего", L"Nothing"},
    {L"Ножницы", L"Snipping"},
    {L"Ножницы: выдели область экрана — снимок попадёт в буфер обмена", L"Snipping: select a screen area — the shot goes to the clipboard"},
    {L"Оверлей включён", L"Overlay on"},
    {L"Оверлей выключен", L"Overlay off"},
    {L"Оверлей сверху", L"Overlay on top"},
    {L"Оверлей скрыт", L"Overlay hidden"},
    {L"Оверлей слева", L"Overlay on the left"},
    {L"Оверлей", L"Overlay"},
    {L"Оверлей: %s · Ctrl+Alt+O — ", L"Overlay: %s · Ctrl+Alt+O — "},
    {L"Ограничение заряда 80% включено", L"80% charge limit on"},
    {L"Ограничение заряда 80%", L"80% charge limit"},
    {L"Ограничение заряда выключено (до 100%)", L"Charge limit off (up to 100%)"},
    {L"Ограничение заряда: прошивка не подтвердила — см. лог", L"Charge limit: firmware did not confirm — see log"},
    {L"Оранж.", L"Orange"},
    {L"Оранжевая", L"Orange"},
    {L"Отключена", L"Disabled"},
    {L"Ошибка EPP, текущее значение: %lu", L"EPP error, current value: %lu"},
    {L"Ошибка Mute — см. лог", L"Mute error — see log"},
    {L"Ошибка автозапуска", L"Autostart error"},
    {L"Ошибка громкости — см. лог", L"Volume error — see log"},
    {L"Ошибка записи (hr %08lX/%08lX/%08lX), в прошивке %ld/%ld/%ld", L"Write error (hr %08lX/%08lX/%08lX), firmware has %ld/%ld/%ld"},
    {L"Ошибка записи CPU Boost", L"CPU Boost write error"},
    {L"Ошибка микрофона — см. лог", L"Microphone error — see log"},
    {L"Ошибка подключения к WMI Lenovo — см. lunacontrol.log", L"Lenovo WMI connection error — see lunacontrol.log"},
    {L"Ошибка режима (hr %08lX), текущий: %s", L"Mode error (hr %08lX), current: %s"},
    {L"Ошибка смены герцовки (код %ld), сейчас %d Гц", L"Refresh rate change error (code %ld), now %d Hz"},
    {L"Ошибка смены разрешения (код %ld), сейчас %d×%d @ %d Гц", L"Resolution change error (code %ld), now %d×%d @ %d Hz"},
    {L"Ошибка яркости (hr %08lX) — см. лог", L"Brightness error (hr %08lX) — see log"},
    {L"Палитра оверлея: %s", L"Overlay palette: %s"},
    {L"Палитра", L"Palette"},
    {L"Фон", L"Background"}, {L"Кнопки", L"Buttons"},
    {L"Акцент", L"Accent"}, {L"Текст", L"Text"},
    {L"Цвет по умолчанию", L"Default color"},
    {L"Цвет возвращён по умолчанию", L"Color reset to default"},
    {L"Цвет %s: #%02X%02X%02X", L"%s color: #%02X%02X%02X"},
    {L"+ Добавить профиль", L"+ Add profile"},
    {L"Убрать профиль", L"Remove profile"},
    {L"Профилей уже максимум — 8", L"Already at the maximum of 8 profiles"},
    {L"Профиль добавлен: показано %d из 8", L"Profile added: showing %d of 8"},
    {L"Профиль убран: показано %d из 8", L"Profile removed: showing %d of 8"},
    {L"Последний профиль не пустой — сначала удали его кнопкой «Удалить»", L"The last profile is not empty — delete it first with Delete"},
    {L"Панель LunaControl", L"LunaControl panel"},
    {L"Параметры", L"Blocks"},
    {L"Пастель", L"Pastel"},
    {L"Перекл. окон", L"Switch windows"},
    {L"Переключаю режим…", L"Switching mode…"},
    {L"Переназначение кнопок", L"Button remapping"},
    {L"По умолчанию", L"Default"},
    {L"Подсветка предупреждений (жёлтый/красный)", L"Alert highlighting (yellow/red)"},
    {L"Подсветка предупреждений оверлея включена", L"Overlay alert highlighting on"},
    {L"Подсветка предупреждений оверлея выключена", L"Overlay alert highlighting off"},
    {L"Время батареи в оверлее (BAT 72% ~2:15)", L"Battery time in overlay (BAT 72% ~2:15)"},
    {L"Время батареи в оверлее включено", L"Overlay battery time on"},
    {L"Время батареи в оверлее выключено", L"Overlay battery time off"},
    {L"Подложка оверлея (классический стиль)", L"Overlay background plate (classic style)"},
    {L"Прозрачность фона", L"Background transparency"},
    {L"Прозрачность панели", L"Panel transparency"},
    {L"Прозрачность панели: %d%%", L"Panel transparency: %d%%"},
    {L"Стартовый экран", L"Start screen"},
    {L"Разделы", L"Sections"},
    {L"Стартовый экран: плитки (при открытии панели)", L"Start screen: tiles (when the panel opens)"},
    {L"Стартовый экран: разделы (как раньше)", L"Start screen: sections (as before)"},
    {L"Шапка", L"Header"},
    {L"Плашки", L"Cards"},
    {L"Обычная", L"Plain"},
    {L"Шапка: плашки", L"Header: cards"},
    {L"Шапка: обычная (как раньше)", L"Header: plain (as before)"},
    {L"Кулер", L"Fan"},
    {L"Батарея", L"Battery"},
    {L"Обводка текста (классический стиль)", L"Text outline (classic style)"},
    {L"Подложка оверлея включена", L"Overlay background plate on"},
    {L"Подложка оверлея выключена", L"Overlay background plate off"},
    {L"Прозрачность фона оверлея: %d%%", L"Overlay background transparency: %d%%"},
    {L"Обводка текста оверлея включена", L"Overlay text outline on"},
    {L"Обводка текста оверлея выключена", L"Overlay text outline off"},
    {L"Подсветка стиков включена", L"Stick lighting on"},
    {L"Подсветка стиков выключена", L"Stick lighting off"},
    {L"Подсветка стиков применена", L"Stick lighting applied"},
    {L"Подсветка стиков", L"Stick lighting"},
    {L"Пока Legion Space установлен, он может реагировать тоже.", L"While Legion Space is installed, it may react too."},
    {L"Полная скорость кулера %s: %ld → %ld об/мин", L"Full fan speed %s: %ld → %ld rpm"},
    {L"Полная скорость кулера", L"Full fan speed"},
    {L"Полный", L"Full"},
    {L"Прав. стик", L"Right stick"},
    {L"Пресет «%s» на ползунках — нажми «Применить кривую»", L"Preset “%s” on the sliders — press “Apply curve”"},
    {L"Пресет оверлея: %s", L"Overlay preset: %s"},
    {L"Пресеты", L"Presets"},
    {L"Применить EPP", L"Apply EPP"},
    {L"Потоки CPU (парковка ядер)", L"CPU threads (core parking)"},
    {L"Применить потоки", L"Apply threads"},
    {L"Без лимита", L"No limit"},
    {L"Потоки CPU: %d из %d применено (парковка ядер, обратимо)", L"CPU threads: %d of %d applied (core parking, reversible)"},
    {L"Потоки CPU: без лимита (%d), парковка снята", L"CPU threads: no limit (%d), parking cap removed"},
    {L"Ошибка потоков CPU, текущее значение: %d%%", L"CPU threads error, current value: %d%%"},
    {L"Меньше потоков — тише и холоднее, максимум справа = без лимита. Действует сразу, обратимо кнопкой «Без лимита».", L"Fewer threads = quieter and cooler, far right = no limit. Applies immediately, reversible with the No limit button."},
    {L"Потоки CPU: лимит %d из %d (%d%%) применён и проверен чтением", L"CPU threads: limit %d of %d (%d%%) applied and verified by readback"},
    {L"Имя профиля: A — клавиатура, B или Esc — назад к навигации", L"Profile name: A opens keyboard, B or Esc returns to navigation"},
    {L"Редактирование имени: B или Esc — назад к навигации", L"Editing name: B or Esc returns to navigation"},
    {L"%s: калибровка не удалась — %s (статус %d, причина 0x%04X). Повтори по инструкции", L"%s: calibration failed — %s (status %d, reason 0x%04X). Retry following the instruction"},
    {L"триггер нажат не до упора, не отпущен до конца или нажат меньше двух раз", L"trigger not fully pressed, not fully released, or pressed fewer than twice"},
    {L"стик отклонён не до упора, не в центре или повёрнут меньше двух оборотов", L"stick not fully deflected, not centered, or rotated fewer than two turns"},
    {L"консоль двигалась или калибровка превысила время", L"console moved or calibration timed out"},
    {L"соединение контроллера изменилось", L"controller connection changed"},
    {L"причина не расшифрована", L"reason not decoded"},
    {L"Применить кривую", L"Apply curve"},
    {L"Применить лимиты", L"Apply limits"},
    {L"Применить", L"Apply"},
    {L"Применяю %s…", L"Applying %s…"},
    {L"Применяю кривую кулера (%hs)…", L"Applying fan curve (%hs)…"},
    {L"Применяю кривую кулера…", L"Applying fan curve…"},
    {L"Применяю лимиты…", L"Applying limits…"},
    {L"Приоритет CPU/GPU (EPP)", L"CPU/GPU priority (EPP)"},
    {L"Проводник", L"Explorer"},
    {L"Устанавливаю…", L"Installing…"},
    {L"%s: запускаю…", L"%s: launching…"},
    {L"%s: проверяю, что данные пошли…", L"%s: verifying data is flowing…"},
    {L"%s: уже работает, ничего менять не нужно", L"%s: already running, nothing to change"},
    {L"%s: установлен и запущен, данные идут", L"%s: installed and running, data is flowing"},
    {L"%s: не удалось запустить (ошибка %lu) — см. лог", L"%s: launch failed (error %lu) — see log"},
    {L"%s: запуск отменён в запросе прав администратора — нажми кнопку ещё раз и подтверди запрос", L"%s: launch cancelled at the administrator prompt — press the button again and confirm the prompt"},
    {L"%s: запущен, но данные не пошли за 20 секунд — см. лог", L"%s: launched, but no data after 20 seconds — see log"},
    {L"RTSS: установлен и запущен", L"RTSS: installed and running"},
    {L"RTSS: установлен, не запущен", L"RTSS: installed, not running"},
    {L"RTSS: не установлен", L"RTSS: not installed"},
    {L"Установить RTSS", L"Install RTSS"},
    {L"Запустить RTSS", L"Start RTSS"},
    {L"RTSS запущен", L"RTSS is running"},
    {L"RTSS нужен только для гладкого произвольного лимита FPS: датчики и кадры свои, а в игре обычно есть свой лимит", L"RTSS is only needed for a smooth arbitrary FPS limit: sensors and frames are built-in, and games usually have their own limiter"},
    {L"%s: открыл официальную страницу guru3d — скачай установщик и пройди мастер установки, жду появления RTSS…", L"%s: opened the official guru3d page — download the installer and run the setup wizard, waiting for RTSS to appear…"},
    {L"%s: установка не появилась за 10 минут — скачай установщик со страницы guru3d, пройди мастер и нажми кнопку ещё раз", L"%s: installation did not appear within 10 minutes — download the installer from the guru3d page, run the wizard and press the button again"},
    {L"%s: не удалось открыть официальную страницу загрузки — см. лог", L"%s: could not open the official download page — see log"},
    {L"Профили", L"Profiles"},
    {L"Профиль %d пустой — сначала «Сохранить текущие»", L"Profile %d is empty — first “Save current”"},
    {L"Профиль %d сохранён (текущие настройки)", L"Profile %d saved (current settings)"},
    {L"Профиль %d удалён", L"Profile %d deleted"},
    {L"Профиль %d уже пустой", L"Profile %d is already empty"},
    {L"Профиль %d", L"Profile %d"},
    {L"Профиль %d: %s %d/%d/%d Вт · %s · %d×%d@%d", L"Profile %d: %s %d/%d/%d W · %s · %d×%d@%d"},
    {L"Профиль %d: пустой", L"Profile %d: empty"},
    {L"Прошивка отклонила запись таблицы (0x%08lX) — пришли лог", L"Firmware rejected the table write (0x%08lX) — send the log"},
    {L"Пульс", L"Pulse"},
    {L"Работают без Legion Space, пока запущена LunaControl. ", L"They work without Legion Space while LunaControl is running. "},
    {L"Размер шрифта оверлея: %d", L"Overlay font size: %d"},
    {L"Разрешение: %d×%d @ %d Гц", L"Resolution: %d×%d @ %d Hz"},
    {L"Проверить всё (самопроверка)", L"Check everything (self-check)"},
    {L"Самопроверка: проверяю…", L"Self-check: running…"},
    {L"Самопроверка: ещё не запускалась", L"Self-check: not run yet"},
    {L"Самопроверка: всё работает (%d/%d)", L"Self-check: everything works (%d/%d)"},
    {L"Самопроверка: работает %d/%d. Недоступно или с запасным путём: %s. Детали — в lunacontrol.log", L"Self-check: %d/%d working. Unavailable or on a fallback: %s. Details in lunacontrol.log"},
    {L"Самопроверка: всё работает (%d/%d), исправлено само: %d", L"Self-check: everything works (%d/%d), auto-fixed: %d"},
    {L"Самопроверка: работает %d/%d, исправлено само: %d. Не удалось исправить или запасной путь: %s. Детали — в lunacontrol.log", L"Self-check: %d/%d working, auto-fixed: %d. Could not fix or on a fallback: %s. Details in lunacontrol.log"},
    {L"⚠ Ошибка: %d", L"⚠ Error: %d"},
    {L"⚠ Самопроверка: не работает — %s. Описание ошибки в «Расширенных»", L"⚠ Self-check: not working — %s. Error description in Advanced"},
    {L"не исправлено", L"not fixed"},
    {L"исправлено само", L"auto-fixed"},
    {L"опционально", L"optional"},
    {L"контроллеры спят/простой — нажмите кнопку на паде", L"controllers asleep/idle — press a button on the pad"},
    {L"Самопроверка: работает %d/%d, контроллеры спят/простой — нажмите кнопку на паде. Детали — в lunacontrol.log", L"Self-check: %d/%d working, controllers asleep/idle — press a button on the pad. Details in lunacontrol.log"},
    {L"Самопроверка: всё работает", L"Self-check: everything works"},
    {L"Самопроверка: контроллеры спят/простой — нажмите кнопку на паде", L"Self-check: controllers asleep/idle — press a button on the pad"},
    {L"и ещё %d — детали в lunacontrol.log", L"and %d more — details in lunacontrol.log"},
    {L"Прошивка Lenovo", L"Lenovo firmware"},
    {L"Права администратора", L"Administrator rights"},
    {L"Перезапустить от администратора", L"Restart as administrator"},
    {L"Прошивка Lenovo отдаётся только процессу с правами администратора — нажми «Перезапустить от администратора» ниже", L"Lenovo firmware is only available to a process with administrator rights — press \u201cRestart as administrator\u201d below"},
    {L"Уже запущена от администратора", L"Already running as administrator"},
    {L"Перезапускаю от администратора…", L"Restarting as administrator…"},
    {L"Запрос прав администратора отклонён — программа продолжает работу без них, прошивка недоступна", L"Administrator request declined — the program keeps running without it, firmware unavailable"},
    {L"Датчики GPU (ADLX)", L"GPU sensors (ADLX)"},
    {L"Счётчики Windows", L"Windows counters"},
    {L"Захват кадров (ETW)", L"Frame capture (ETW)"},
    {L"Контроллеры (HID)", L"Controllers (HID)"},
    {L"RTSS (лимит FPS)", L"RTSS (FPS limit)"},
    {L"Панель", L"Panel"},
    {L"Автозапуск", L"Autostart"},
    {L"Экран и яркость", L"Display and brightness"},
    {L"Звук и микрофон", L"Sound and microphone"},
    {L"Расширенные", L"Advanced"},
    {L"Вибрация применена — предпросмотр вибрации", L"Vibration applied — vibration preview"},
    {L"Предпросмотр вибрации недоступен — XInput не отвечает", L"Vibration preview unavailable — XInput not responding"},
    {L"Режим", L"Mode"},
    {L"Режимы (TDP)", L"Modes (TDP)"},
    {L"Быстрые действия", L"Quick actions"},
    {L"Режим: %s", L"Mode: %s"},
    {L"Режим: --", L"Mode: --"},
    {L"Резервная копия настроек", L"Back up settings"},
    {L"Резервная копия не удалась — см. лог", L"Backup failed — see log"},
    {L"Резервная копия: папка %s рядом с exe", L"Backup: folder %s next to the exe"},
    {L"Розовая", L"Pink"},
    {L"Сброс всех кнопок", L"Reset all buttons"},
    {L"Сброс к исходной", L"Reset to original"},
    {L"Сброс не удался — геймпад не найден", L"Reset failed — gamepad not found"},
    {L"Свернуть окно", L"Minimize window"},
    {L"Сверху", L"Top"},
    {L"Светлая", L"Light"},
    {L"Сильная", L"Strong"},
    {L"Синий", L"Blue"},
    {L"Синяя", L"Blue"},
    {L"Система", L"System"},
    {L"Скриншот", L"Screenshot"},
    {L"Скрыть", L"Hide"},
    {L"Слабая", L"Weak"},
    {L"Слева", L"Left"},
    {L"Слот хранит режим, лимиты, EPP, кривую, FPS, экран, звук и геймпад", L"A slot stores mode, limits, EPP, curve, FPS, display, sound and gamepad"},
    {L"Снимок при запуске недоступен — см. лог", L"Startup snapshot unavailable — see log"},
    {L"Состояние при запуске", L"Startup state"},
    {L"Сохранить", L"Save"},
    {L"Спираль", L"Spiral"},
    {L"Средняя", L"Medium"},
    {L"Статич.", L"Static"},
    {L"Стик — навигация · A — выбрать · B — назад · LB/RB — разделы", L"Stick — navigate · A — select · B — back · LB/RB — sections"},
    {L"Тачпад включён", L"Touchpad on"},
    {L"Тачпад выключен", L"Touchpad off"},
    {L"Тачпад", L"Touchpad"},
    {L"Сон контроллеров", L"Controller sleep"},
    {L"Через какое время бездействия контроллеры уходят в сон. «Никогда» — не уходить в сон. Текущее значение из контроллера не читается — подсвечено сохранённое в программе.", L"How long controllers idle before sleeping. Never = do not sleep. The current value is not read from the controller — the value saved in the program is highlighted."},
    {L"5 мин", L"5 min"}, {L"10 мин", L"10 min"},
    {L"15 мин", L"15 min"}, {L"30 мин", L"30 min"},
    {L"60 мин", L"60 min"}, {L"Никогда", L"Never"},
    {L"Сон контроллеров: %d мин бездействия", L"Controller sleep: %d min idle"},
    {L"Сон контроллеров отключён (не уходить в сон)", L"Controller sleep off (never sleep)"},
    {L"Геймпад не найден — сон контроллеров не изменён", L"Gamepad not found — controller sleep not changed"},
    {L"Текущие назначения из контроллера не читаются — ", L"Current assignments cannot be read from the controller — "},
    {L"Текущий лимит: %d FPS (глобальный профиль RTSS)", L"Current limit: %d FPS (RTSS global profile)"},
    {L"Текущий лимит: --", L"Current limit: --"},
    {L"Текущий лимит: выключен (глобальный профиль RTSS)", L"Current limit: off (RTSS global profile)"},
    {L"Тема панели: %s", L"Panel theme: %s"},
    {L"Тема", L"Theme"},
    {L"Палитра", L"Palette"},
    {L"Вибрация при запуске панели", L"Vibration on panel startup"},
    {L"Вибрация при запуске панели включена", L"Vibration on panel startup on"},
    {L"Вибрация при запуске панели выключена", L"Vibration on panel startup off"},
    {L"Цвет панели: #%02X%02X%02X", L"Panel color: #%02X%02X%02X"},
    {L"Температуры", L"Temperatures"},
    {L"Тихий", L"Quiet"},
    {L"Только FPS", L"FPS only"},
    {L"Тёмная", L"Dark"},
    {L"Тёплая", L"Warm"},
    {L"Удалить", L"Delete"},
    {L"Фиолет.", L"Purple"},
    {L"Фиолетовая", L"Purple"},
    {L"Ширина панели", L"Panel width"},
    {L"Ширина панели: %d", L"Panel width: %d"},
    {L"Шрифт", L"Font"},
    {L"Экран и звук", L"Display and sound"},
    {L"Яркость подсветки", L"Lighting brightness"},
    {L"Яркость", L"Brightness"},
    {L"активное окно", L"active window"},
    {L"включена", L"on"},
    {L"выключена", L"off"},
    {L"зарядка", L"charging"},
    {L"кнопки раскладки работают", L"layout buttons work"},
    {L"от батареи", L"on battery"},
    {L"от сети", L"on AC power"},
    {L"показаны сохранённые в программе. Стрелки применяют сразу.", L"the ones saved in the app are shown. Arrows apply immediately."},
    {L"показывается", L"shown"},
    {L"сверху → слева → выключен", L"top → left → off"},
    {L"сверху", L"top"},
    {L"скрыт", L"hidden"},
    {L"слева", L"left"},
    {L"Оверлей: %s · Ctrl+Alt+O — сверху → слева → выключен", L"Overlay: %s · Ctrl+Alt+O — top → left → off"},
    {L"Ctrl+Alt+O занята другой программой — кнопки раскладки работают", L"Ctrl+Alt+O is taken by another program — layout buttons work"},
    {L"Текущие назначения из контроллера не читаются — показаны сохранённые в программе. Стрелки применяют сразу.", L"Current assignments cannot be read from the controller — the ones saved in the app are shown. Arrows apply immediately."},
    {L"Работают без Legion Space, пока запущена LunaControl. Пока Legion Space установлен, он может реагировать тоже.", L"They work without Legion Space while LunaControl is running. While Legion Space is installed, it may react too."},
    {L"Плитки", L"Tiles"},
    {L"Изменить", L"Edit"},
    {L"+ Добавить", L"+ Add"},
    {L"тап", L"tap"},
    {L"вкл", L"on"},
    {L"Тёплый", L"Warm"},
    {L"Звук", L"Sound"},
    {L"Микрофон", L"Microphone"},
    {L"Заряд 80%", L"Charge 80%"},
    {L"След. окно", L"Next window"},
    {L"Пред. окно", L"Prev window"},
    {L"Плитка %d: %s", L"Tile %d: %s"},
    {L"Плитка добавлена: %s. Стрелками ниже можно сменить функцию", L"Tile added: %s. Use the arrows below to change its function"},
    {L"Плиток уже максимум — 12", L"Already at the maximum of 12 tiles"},
    {L"Плитка убрана", L"Tile removed"},
    {L"Плитки: выбери плитку, стрелки меняют её функцию, «Убрать» удаляет", L"Tiles: pick a tile, arrows change its function, Remove deletes it"},
    {L"Плитки сохранены", L"Tiles saved"},
    {L"нет RTSS", L"no RTSS"}, {L"RTSS выкл", L"RTSS off"},
    {L"RTSS не установлен — лимит FPS недоступен, установить можно в разделе «Лимит FPS»",
     L"RTSS is not installed — FPS limit unavailable, install it in the FPS limit section"},
    {L"RTSS установлен, но не запущен — лимит FPS недоступен, запустить можно в разделе «Лимит FPS»",
     L"RTSS is installed but not running — FPS limit unavailable, start it in the FPS limit section"},
    {L"Герцовка", L"Refresh rate"}, {L"Разрешение", L"Resolution"},
    {L"Подсветка", L"Stick light"}, {L"Автопрофиль", L"Auto profile"},
    {L"Диспетчер", L"Task Mgr"}, {L"Завершить", L"End task"},
    {L"Слабая", L"Weak"}, {L"Средняя", L"Medium"}, {L"Сильная", L"Strong"},
    {L"Язык / Language", L"Язык / Language"},
    {L"Русский", L"Русский"},
    {L"Сохранить текущие", L"Save current"},
    {L"Макросы", L"Macros"},
    {L"Макрос %d", L"Macro %d"},
    {L"Макрос 1", L"Macro 1"}, {L"Макрос 2", L"Macro 2"},
    {L"Макрос 3", L"Macro 3"}, {L"Макрос 4", L"Macro 4"},
    {L"Записать", L"Record"}, {L"Стоп", L"Stop"},
    {L"Очистить", L"Clear"}, {L"Тест", L"Test"},
    {L"пустой", L"empty"},
    {L"Запись макроса %d: нажимай клавиши и мышь, Esc — стоп (до 32 шагов, 10 с). Клики по панели не записываются",
     L"Recording macro %d: press keys and mouse, Esc stops (up to 32 steps, 10 s). Clicks on the panel are not recorded"},
    {L"Макрос %d записан: %d шагов", L"Macro %d recorded: %d steps"},
    {L"Запись отменена — макрос %d без изменений", L"Recording cancelled — macro %d unchanged"},
    {L"Макрос %d очищен", L"Macro %d cleared"},
    {L"Макрос %d пустой — сначала запиши его", L"Macro %d is empty — record it first"},
    {L"Играю макрос %d (%d шагов)", L"Playing macro %d (%d steps)"},
    {L"Повтор при удержании", L"Repeat while held"},
    {L"Режим макроса", L"Macro mode"},
    {L"Обычный", L"Normal"},
    {L"Повтор", L"Repeat"},
    {L"Удержание клавиши", L"Hold key"},
    {L"Макрос %d: режим — обычный", L"Macro %d: mode — normal"},
    {L"Макрос %d: режим — повтор при удержании, интервал %d мс", L"Macro %d: mode — repeat while held, interval %d ms"},
    {L"Макрос %d: режим — удержание клавиши (push-to-talk)", L"Macro %d: mode — hold key (push-to-talk)"},
    {L"Интервал повтора", L"Repeat interval"},
    {L"%d мс", L"%d ms"},
    {L"Макрос %d: повтор при удержании включён, интервал %d мс",
     L"Macro %d: repeat while held on, interval %d ms"},
    {L"Макрос %d: повтор при удержании выключен",
     L"Macro %d: repeat while held off"},
    {L"Макрос %d: интервал повтора %d мс",
     L"Macro %d: repeat interval %d ms"},
    {L"Игровой", L"Gaming"},
    {L"Назначь макрос кнопкам Y1/Y2/Y3/M2/M3 стрелками выше или кнопкам Legion L/R",
     L"Assign a macro to Y1/Y2/Y3/M2/M3 with the arrows above or to Legion L/R"},
    {L"ЛКМ", L"LMB"}, {L"ПКМ", L"RMB"}, {L"СКМ", L"MMB"},
    {L"колесо", L"wheel"},
    {L"Автопрофиль по игре", L"Auto profile per game"},
    {L"Привязать текущую игру", L"Bind current game"},
    {L"Отвязать", L"Unbind"},
    {L"Привязок нет", L"No bindings"},
    {L"Открой панель поверх игры и нажми «Привязать текущую игру». Профиль применится сам при запуске игры, а после выхода вернётся прежний",
     L"Open the panel over the game and press \u201cBind current game\u201d. The profile applies itself when the game starts and the previous one returns after exit"},
    {L"Автопрофиль: %s → Профиль %d", L"Auto profile: %s → Profile %d"},
    {L"Игра закрыта — вернул настройки до игры", L"Game closed — restored pre-game settings"},
    {L"До игры", L"Before game"},
    {L"Сначала запусти игру и открой панель поверх неё", L"Launch the game first and open the panel over it"},
    {L"Привязка: %s → Профиль %d", L"Bound: %s → Profile %d"},
    {L"Привязка профиля %d удалена", L"Binding for profile %d removed"},
    {L"У профиля %d нет привязки", L"Profile %d has no binding"},
    {L"Автопрофиль включён", L"Auto profile on"},
    {L"Автопрофиль выключен", L"Auto profile off"},
    {L"Переименовать", L"Rename"},
    {L"Имя профиля", L"Profile name"},
    {L"%s: %s %d/%d/%d Вт · %s · %d×%d@%d", L"%s: %s %d/%d/%d W · %s · %d×%d@%d"},
    {L"%s: пустой", L"%s: empty"},
    {L"%s пустой — сначала «Сохранить текущие»", L"%s is empty — first \u201cSave current\u201d"},
    {L"%s сохранён (текущие настройки)", L"%s saved (current settings)"},
    {L"%s удалён", L"%s deleted"},
    {L"%s уже пустой", L"%s is already empty"},
    {L"Нажми ещё раз, чтобы удалить %s", L"Press again to delete %s"},
    {L"Не удалось удалить %s — см. лог", L"Could not delete %s — see log"},
    {L"Автопрофиль: %s → %s · %s", L"Auto profile: %s → %s · %s"},
    {L"Привязка: %s → %s", L"Bound: %s → %s"},
    {L"Привязка удалена: %s", L"Binding removed: %s"},
    {L"У %s нет привязки", L"%s has no binding"},
    {L"Профиль переименован: %s", L"Profile renamed: %s"},
    {L"Имя сброшено: %s", L"Name reset: %s"},
    {L"%s применён: %s", L"%s applied: %s"},
    {L"%s применён частично (%d ок, %d не удалось): %s",
     L"%s applied partially (%d ok, %d failed): %s"},
    {L"Выбери профиль стрелками, введи имя и нажми «Переименовать». Пустое имя — сброс к «Профиль N»",
     L"Pick a profile with the arrows, type a name and press \u201cRename\u201d. Empty name resets to \u201cProfile N\u201d"},
    {L"Игра закрыта — вернул настройки до игры: %s",
     L"Game closed — restored pre-game settings: %s"},
    {L"Калибровка", L"Calibration"},
    {L"Стик L", L"Stick L"}, {L"Стик R", L"Stick R"},
    {L"Триггер L", L"Trigger L"}, {L"Триггер R", L"Trigger R"},
    {L"Тёплый фильтр", L"Warm filter"},
    {L"Тепло", L"Warmth"},
    {L"Гамма-фильтр для вечера: обратим, скриншоты не затрагивает. 0% — обычный цвет",
     L"Evening gamma filter: reversible, screenshots unaffected. 0% is normal color"},
    {L"Тёплый фильтр: %d%%", L"Warm filter: %d%%"},
    {L"Тёплый фильтр выключен — цвет восстановлен", L"Warm filter off — color restored"},
    {L"Драйвер отклонил тёплый фильтр — см. лог", L"Driver rejected the warm filter — see log"},
    {L"Стоп/Готово", L"Stop/Done"},
    {L"Отмена калибровки", L"Cancel calibration"},
    {L"Выбери, что калибровать. Одна калибровка за раз, контроллеры должны быть подключены. В конце мотор может дважды дёрнуться.",
     L"Pick what to calibrate. One calibration at a time, controllers must be connected. The motor may shake twice at the end."},
    {L"Вращай стик по кругу до упора 2–3 раза, верни в центр и нажми «Стоп/Готово». Осталось %d с",
     L"Rotate the stick in a full circle 2-3 times, return it to center and press \u201cStop/Done\u201d. %d s left"},
    {L"Нажми триггер до упора несколько раз, отпусти и нажми «Стоп/Готово». Осталось %d с",
     L"Press the trigger fully several times, release it and press \u201cStop/Done\u201d. %d s left"},
    {L"%s: стоп отправлен, жду ответ контроллера… В конце мотор может дважды дёрнуться",
     L"%s: stop sent, waiting for the controller reply… The motor may shake twice at the end"},
    {L"%s: время вышло — стоп отправлен автоматически, жду ответ контроллера…",
     L"%s: time is up — stop sent automatically, waiting for the controller reply…"},
    {L"%s: отмена — стоп отправлен, жду ответ контроллера…",
     L"%s: cancelled — stop sent, waiting for the controller reply…"},
    {L"%s: калибровка успешна (ответ контроллера)",
     L"%s: calibration succeeded (controller reply)"},
    {L"%s: контроллер сообщил об ошибке калибровки (статус %d) — повтори",
     L"%s: controller reported a calibration error (status %d) — try again"},
    {L"%s: стоп отправлен, ответ контроллера не пришёл — проверь результат вручную, подробности в логе",
     L"%s: stop sent, no controller reply — check the result manually, details in the log"},
    {L"%s: стоп отправлен по тайм-ауту, ответ контроллера не пришёл — проверь результат вручную, подробности в логе",
     L"%s: stop sent on timeout, no controller reply — check the result manually, details in the log"},
    {L"%s: калибровка отменена", L"%s: calibration cancelled"},
    {L"%s: контроллеры отключились, калибровка прервана",
     L"%s: controllers disconnected, calibration aborted"},
    {L"Геймпад не найден — калибровка не запущена",
     L"Gamepad not found — calibration not started"},
    {L"%s: не удалось отправить старт калибровки — контроллеры подключены? См. лог",
     L"%s: could not send calibration start — are the controllers connected? See log"},
    {L"%s: не удалось отправить стоп калибровки — см. лог",
     L"%s: could not send calibration stop — see log"},
    {L"%s уже калибруется — нажми «Стоп/Готово» или «Отмена калибровки»",
     L"%s is already calibrating — press \u201cStop/Done\u201d or \u201cCancel calibration\u201d"},
    {L"%s: контроллер сообщил об успехе — нажми «Стоп/Готово»",
     L"%s: controller reported success — press \u201cStop/Done\u201d"},
    {L"%s: контроллер сообщил об ошибке (статус %d) — нажми «Стоп/Готово»",
     L"%s: controller reported an error (status %d) — press \u201cStop/Done\u201d"},
    {L"%s: калибровка завершена (ответ контроллера, статус %d)",
     L"%s: calibration completed (controller reply, status %d)"},
    {L"%s: контроллер вернул неизвестный статус %d — проверь результат вручную, подробности в логе",
     L"%s: controller returned unknown status %d — check the result manually, details in the log"},
    {L"Тест геймпада", L"Gamepad test"},
    {L"Нажимай кнопки и двигай стики — состояние обновляется вживую. B — скрыть панель",
     L"Press buttons and move the sticks — state updates live. B hides the panel"},
    {L"Геймпад не подключён (XInput)", L"Gamepad not connected (XInput)"},
    {L"смещение", L"offset"},
    {L"Y1/Y2/Y3/M2/M3: читаются из HID-отчётов (макросы)", L"Y1/Y2/Y3/M2/M3: read from HID reports (macros)"},
    {L"Чувствительность X", L"Sensitivity X"},
    {L"Следующее окно", L"Next window"},
    {L"Нет окон для переключения", L"No windows to switch to"},
    {L"Предыдущее окно", L"Previous window"},
    {L"Чувствительность Y", L"Sensitivity Y"},
    {L"Задержка активации", L"Activation delay"},
    {L"Кнопка активации", L"Activation button"},
    {L"Режим активации", L"Activation mode"},
    {L"Нет (всегда)", L"None (always)"},
    {L"Удержание", L"Hold"},
    {L"Переключатель", L"Toggle"},
    {L"Правый", L"Right"},
    {L"Левый", L"Left"},
    // v2.6.3 stick cursor
    {L"Стик-курсор", L"Stick cursor"},
    {L"Один из стиков двигает курсор, LT и RT кликают левой и правой кнопкой мыши (назначение ниже). При открытой панели движение и клики приостановлены. В игре стик и триггеры продолжит видеть и игра, поэтому для игр удобна кнопка активации.",
     L"One stick drives the cursor, LT and RT click the left and right mouse buttons (assignment below). Movement and clicks pause while the panel is open. In a game the stick and triggers keep reaching the game too, so an activation button helps there."},
    {L"Включить стик-курсор", L"Enable stick cursor"},
    {L"Стик", L"Stick"},
    {L"Мёртвая зона стика", L"Stick dead zone"},
    {L"Стик-курсор включён", L"Stick cursor on"},
    {L"Стик-курсор выключен", L"Stick cursor off"},
    {L"Стик-курсор: кнопка %s, режим %s", L"Stick cursor: button %s, mode %s"},
    // v2.6.4 stick cursor LT/RT clicks
    {L"Клики LT/RT", L"LT/RT clicks"},
    {L"LT — левая, RT — правая", L"LT left, RT right"},
    {L"LT — правая, RT — левая", L"LT right, RT left"},
    {L"LT занята активацией: её клик отключён, второй триггер кликает как обычно",
     L"LT is the activation button: its click is off, the other trigger clicks as usual"},
    {L"RT занята активацией: её клик отключён, второй триггер кликает как обычно",
     L"RT is the activation button: its click is off, the other trigger clicks as usual"},
    {L"Стик-курсор: клики %s", L"Stick cursor: clicks %s"},
    {L"Макросы на Y1/Y2/Y3/M2/M3 срабатывают напрямую по кнопкам, пока запущена LunaControl",
     L"Macros on Y1/Y2/Y3/M2/M3 trigger directly from the buttons while LunaControl is running"},
    {L"Сессии", L"Sessions"},
    {L"Только игровые сессии. Данные хранятся локально в папке Sessions и никуда не отправляются.", L"Game sessions only. Data stays locally in the Sessions folder and is never sent anywhere."},
    {L"Удалить все сессии", L"Delete all sessions"},
    {L"Удалить все записанные сессии? Файлы сводок и CSV в папке Sessions будут удалены.", L"Delete all recorded sessions? Summary and CSV files in the Sessions folder will be deleted."},
    {L"Все сессии удалены", L"All sessions deleted"},
    {L"Назначить текущую программу игрой", L"Mark current program as game"},
    {L"Исключить текущую программу", L"Exclude current program"},
    {L"Назначенные игры", L"Marked games"},
    {L"Исключения", L"Exclusions"},
    {L"Убрать", L"Remove"},
    {L"нет", L"none"},
    {L"Запись ждёт кадры FPS от RTSS", L"Recording waits for RTSS FPS frames"},
    {L"Игра назначена: %s. Запись начнётся по кадрам FPS", L"Game marked: %s. Recording starts on FPS frames"},
    {L"Программа исключена: %s", L"Program excluded: %s"},
    {L"Не удалось определить текущую программу", L"Could not determine the current program"},
    {L"Убрано из списка: %s", L"Removed from list: %s"},
    {L"Кандидат: %s, жду кадры RTSS или привязку профиля", L"Candidate: %s, waiting for RTSS frames or a profile binding"},
    {L"Запись ждёт игру: нужны кадры RTSS или привязка профиля", L"Waiting for a game: RTSS frames or a profile binding needed"},
    {L"Пока нет записанных сессий. Запусти игру минимум на минуту, сводка появится здесь.", L"No recorded sessions yet. Run a game for at least a minute and the summary will appear here."},
    {L"Данных мало: сессий этой игры %d, для трендов нужно ещё %d. Ниже только явные упоры.", L"Not enough data: %d sessions of this game, %d more needed for trends. Only clear bottlenecks below."},
    {L"Упор в температуру: максимум %.0f°C, FPS второй половины %.0f против %.0f в первой. Попробуй пресет кулера «Игровой» или лимит на шаг ниже.", L"Thermal ceiling: max %.0f°C, second-half FPS %.0f vs %.0f in the first. Try the Gaming fan preset or a limit one step lower."},
    {L"Мощность упирается в лимит: %.0f%% времени у SPL %d Вт, а температура не выше %.0f°C. Есть запас, попробуй лимит %d Вт и сравни следующую сессию.", L"Power pinned at the limit: %.0f%% of the time at SPL %d W, temperature no higher than %.0f°C. There is headroom, try a %d W limit and compare the next session."},
    {L"Лимит FPS мешает ровности: средний FPS %.0f при лимите %d, разброс frame time %.1f мс. Попробуй лимит %d, картинка может стать ровнее.", L"FPS limit hurts smoothness: average FPS %.0f at a %d limit, frame time spread %.1f ms. Try a %d limit, the picture may get smoother."},
    {L"Похоже на упор в процессор: GPU загружена в среднем на %.0f%%, средний FPS %.0f, ниже 30 FPS %.0f%% времени. Попробуй EPP ближе к CPU или больше потоков.", L"Looks CPU-bound: GPU load averages %.0f%%, average FPS %.0f, below 30 FPS %.0f%% of the time. Try EPP closer to CPU or more threads."},
    {L"Упор в графику: GPU в среднем %.0f%%, температура не выше %.0f°C, средний FPS %.0f. Поможет лимит повыше или разрешение/FSR полегче.", L"GPU-bound: GPU averages %.0f%%, temperature no higher than %.0f°C, average FPS %.0f. A higher limit or lighter resolution/FSR will help."},
    {L"От батареи расход быстрый: %d%% → %d%% за %d мин, около %.0f%% в час. Для батареи попробуй отдельный профиль с лимитом пониже и лимитом FPS.", L"Fast battery drain: %d%% to %d%% in %d min, about %.0f%% per hour. For battery, try a separate profile with a lower limit and an FPS cap."},
    {L"Мощность впустую: при SPL %d Вт средний FPS %.0f, при %d Вт %.0f, а температура выше на %.0f°C. Прирост не стоит шума, верни %d Вт.", L"Wasted power: at SPL %d W average FPS %.0f, at %d W %.0f, with temperature %.0f°C higher. The gain is not worth the noise, go back to %d W."},
    {L"Температура выросла со временем: средняя %.0f°C против %.0f°C %lld дн. назад при том же лимите %d Вт. Похоже на пыль или термопасту.", L"Temperature crept up over time: average %.0f°C vs %.0f°C %lld days ago at the same %d W limit. Looks like dust or thermal paste."},
    {L"Просадки повторяются: в %d из %d сессий ниже 30 FPS было от 10%% времени, в среднем %.0f%%. Это не случайный бой, а закономерность настроек или сцены.", L"Dips repeat: in %d of %d sessions, below 30 FPS was at least 10%% of the time, %.0f%% on average. This is a pattern of settings or scene, not one fight."},
    {L"Явных проблем по сессиям не видно: упоров в температуру, лимит и батарею правила не нашли.", L"No clear problems in the sessions: the rules found no thermal, limit or battery bottlenecks."},
    {L"Длительность: %d мин %d с", L"Duration: %d min %d s"},
    {L"FPS средний %.0f, минимальный %.0f; ниже 30: %.0f%%, ниже 60: %.0f%%", L"FPS average %.0f, minimum %.0f; below 30: %.0f%%, below 60: %.0f%%"},
    {L"Frame time средний %.1f мс, разброс %.1f мс", L"Frame time average %.1f ms, spread %.1f ms"},
    {L"FPS: нет данных (RTSS не отдавал кадры этой игры)", L"FPS: no data (RTSS did not report frames for this game)"},
    {L"Температура CPU %.0f/%.0f°C, GPU %.0f/%.0f°C (средняя/макс)", L"Temperature CPU %.0f/%.0f°C, GPU %.0f/%.0f°C (avg/max)"},
    {L"Температуры: нет данных", L"Temperatures: no data"},
    {L"Мощность средняя %.1f Вт, кулер %.0f/%.0f об/мин", L"Average power %.1f W, fan %.0f/%.0f rpm"},
    {L"Батарея %d%% → %d%%%s", L"Battery %d%% to %d%%%s"},
    {L" (от сети)", L" (on AC)"},
    {L"Настройки: %s, лимиты %d/%d/%d Вт, EPP %d, лимит FPS %s, потоки %d", L"Settings: %s, limits %d/%d/%d W, EPP %d, FPS limit %s, threads %d"},
    {L"выкл", L"off"},
    {L"Сравнение: средний FPS %.0f против %.0f в прошлых %d сессиях на других настройках, температура %.0f°C против %.0f°C, кулер %.0f против %.0f об/мин", L"Comparison: average FPS %.0f vs %.0f in the previous %d sessions on other settings, temperature %.0f°C vs %.0f°C, fan %.0f vs %.0f rpm"},
    {L"Сессия %s сохранена: %d мин, средний FPS %.0f", L"Session %s saved: %d min, average FPS %.0f"},
    {L"Сессия %s сохранена: %d мин, FPS нет данных", L"Session %s saved: %d min, no FPS data"},
    {L"Запись сессий включена", L"Session recording on"},
    {L"Запись сессий выключена", L"Session recording off"},
    {L"Запись выключена", L"Recording is off"},
    {L"Идёт запись: %s, %d мин %d с", L"Recording: %s, %d min %d s"},
    {L"Кандидат: %s, жду подтверждение игры (кадры RTSS или полный экран)", L"Candidate: %s, waiting to confirm a game (RTSS frames or full screen)"},
    {L"Запись ждёт игру на переднем плане", L"Recording waits for a game in the foreground"},
    {L"Сессий пока нет", L"No sessions yet"},
    {L"мин", L"min"},
    {L"Сессия 0 из 0", L"Session 0 of 0"},
    {L"Сессия %d из %d", L"Session %d of %d"},
    {L"Сводка появится после первой сессии от 60 секунд.", L"The summary will appear after the first session of 60 seconds or more."},
    {L"Записывать игровые сессии", L"Record game sessions"},
    {L"Сводка сессии", L"Session summary"},
    {L"Рекомендации по сессиям", L"Recommendations from sessions"},
    {L"Открыть папку сессий", L"Open sessions folder"},
};
static const wchar_t* T(const wchar_t* ru) {
    if (!ru || g_lang == 0) return ru;
    for (auto& p : STR_TABLE)
        if (wcscmp(p.ru, ru) == 0) return p.en;
    return ru;
}
struct LabelReg { HWND h; std::wstring ru; };
static std::vector<LabelReg> g_labelReg;
static void RegisterLabel(HWND h, const wchar_t* ru) {
    if (h && ru && *ru) g_labelReg.push_back({h, ru});
}
// v2.2.6: remove by HWND, not pop_back: an empty-text static is
// never registered, so pop_back removed the PREVIOUS label
// (a section intro stayed English after a language switch).
static void UnregisterLabel(HWND h) {
    for (size_t i = g_labelReg.size(); i-- > 0;)
        if (g_labelReg[i].h == h) { g_labelReg.erase(g_labelReg.begin() + i); return; }
}
static void RelabelRegistered() {
    for (auto& r : g_labelReg)
        if (IsWindow(r.h)) {
            SetWindowTextW(r.h, T(r.ru.c_str()));
            InvalidateRect(r.h, nullptr, TRUE);
        }
}

static void Log(const char* fmt, ...) {
    char buf[1024]; va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
    if (!g_log) return;
    time_t t = time(nullptr); struct tm tmv;
    localtime_s(&tmv, &t);
    char ts[32]; strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tmv);
    AcquireSRWLockExclusive(&g_logLock);
    if (g_log) {
        fprintf(g_log, "[%s] %s\n", ts, buf);
        fflush(g_log);
    }
    ReleaseSRWLockExclusive(&g_logLock);
}
// Wide -> UTF-8 for logging. (%ls in vsnprintf fails the whole
// conversion on characters outside the ANSI codepage, which produced
// empty log lines for Bluetooth device names.)
static std::string ToUtf8(const wchar_t* w) {
    if (!w || !*w) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return "?";
    std::string s(n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
    return s;
}

// v2.6.8: Windows version in the log at startup, so a log sent
// by another user shows which Windows they run (custom builds
// like Spectre included). No personal data: no user name, no
// computer name, no product ID. Numbers from RtlGetVersion
// (not shimmed by compatibility manifests, unlike
// GetVersionEx); edition/display strings from the registry
// CurrentVersion key, best effort. Any failure is logged
// honestly instead of guessed.
static void LogWindowsVersion() {
    typedef struct {
        ULONG dwOSVersionInfoSize;
        ULONG dwMajorVersion;
        ULONG dwMinorVersion;
        ULONG dwBuildNumber;
        ULONG dwPlatformId;
        WCHAR szCSDVersion[128];
    } RTL_OSVERSIONINFOW_LC;
    typedef LONG (WINAPI* RtlGetVersionFn)(RTL_OSVERSIONINFOW_LC*);
    unsigned long major = 0, minor = 0, build = 0;
    long rtlStatus = -1;
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    RtlGetVersionFn rtl = ntdll ? (RtlGetVersionFn)GetProcAddress(
        ntdll, "RtlGetVersion") : nullptr;
    if (rtl) {
        RTL_OSVERSIONINFOW_LC vi = {};
        vi.dwOSVersionInfoSize = sizeof(vi);
        rtlStatus = rtl(&vi);
        if (rtlStatus == 0) {
            major = vi.dwMajorVersion;
            minor = vi.dwMinorVersion;
            build = vi.dwBuildNumber;
        }
    }
    // Edition strings, best effort (absent on some builds).
    wchar_t product[128] = {}, display[64] = {}, edition[64] = {},
            ubrStr[32] = {};
    DWORD ubr = 0;
    HKEY key = nullptr;
    LONG regErr = RegOpenKeyExW(HKEY_LOCAL_MACHINE,
        L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", 0,
        KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key);
    if (regErr == ERROR_SUCCESS && key) {
        auto readStr = [&](const wchar_t* name, wchar_t* dst, DWORD cap) {
            DWORD type = 0, bytes = cap * sizeof(wchar_t);
            if (RegQueryValueExW(key, name, nullptr, &type,
                                 (BYTE*)dst, &bytes) != ERROR_SUCCESS ||
                type != REG_SZ)
                dst[0] = 0;
            dst[cap - 1] = 0;
        };
        readStr(L"ProductName", product, 128);
        readStr(L"DisplayVersion", display, 64);
        readStr(L"EditionID", edition, 64);
        DWORD type = 0, bytes = sizeof(ubr);
        if (RegQueryValueExW(key, L"UBR", nullptr, &type,
                             (BYTE*)&ubr, &bytes) == ERROR_SUCCESS &&
            type == REG_DWORD) {
            swprintf(ubrStr, 32, L".%lu", (unsigned long)ubr);
        }
        RegCloseKey(key);
    }
    // Native architecture (the OS, not this process).
    SYSTEM_INFO si = {};
    GetNativeSystemInfo(&si);
    const char* arch = "unknown";
    switch (si.wProcessorArchitecture) {
        case PROCESSOR_ARCHITECTURE_AMD64: arch = "x64"; break;
        case PROCESSOR_ARCHITECTURE_ARM64: arch = "arm64"; break;
        case PROCESSOR_ARCHITECTURE_INTEL: arch = "x86"; break;
        case PROCESSOR_ARCHITECTURE_ARM:   arch = "arm"; break;
        default: break;
    }
    if (rtlStatus == 0) {
        Log("windows: %lu.%lu build %lu%s arch=%s product=\"%s\" "
            "display=\"%s\" edition=\"%s\" (regErr=%ld)",
            major, minor, build, ToUtf8(ubrStr).c_str(), arch,
            product[0] ? ToUtf8(product).c_str() : "-",
            display[0] ? ToUtf8(display).c_str() : "-",
            edition[0] ? ToUtf8(edition).c_str() : "-",
            (long)regErr);
    } else {
        Log("windows: RtlGetVersion failed (status=%ld) arch=%s "
            "product=\"%s\" display=\"%s\" edition=\"%s\" (regErr=%ld)",
            rtlStatus, arch,
            product[0] ? ToUtf8(product).c_str() : "-",
            display[0] ? ToUtf8(display).c_str() : "-",
            edition[0] ? ToUtf8(edition).c_str() : "-",
            (long)regErr);
    }
}

// ---------- crash guard ----------
// Log exception code/address before dying so a crash leaves evidence
// in lunacontrol.log (v0.3.2 closed silently after a WinRT timeout).
static LONG WINAPI CrashFilter(EXCEPTION_POINTERS* ep) {
    DWORD code = ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionCode : 0;
    void* addr = ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionAddress : nullptr;
    HMODULE mod = nullptr;
    char modName[MAX_PATH] = "?";
    if (addr && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   (LPCSTR)addr, &mod) && mod)
        GetModuleFileNameA(mod, modName, MAX_PATH);
    Log("CRASH unhandled exception code=0x%08lX addr=%p module=%s offset=0x%llX",
        code, addr, modName,
        (unsigned long long)((char*)addr - (char*)mod));
    if (g_log) fflush(g_log);
    return EXCEPTION_EXECUTE_HANDLER;
}
static void InstallCrashGuard() {
    SetUnhandledExceptionFilter(CrashFilter);
    Log("crash guard installed");
}

// ---------- WMI plumbing (from proven test_write2.cpp) ----------
static IWbemServices* g_svc = nullptr;
static std::wstring g_gamezonePath, g_otherPath, g_fanPath;

struct ClassCache { const wchar_t* name; IWbemClassObject* obj; };
static ClassCache g_classes[6] = {};
static IWbemClassObject* GetClassObj(const wchar_t* cls) {
    for (auto& c : g_classes) if (c.name && wcscmp(c.name, cls) == 0) return c.obj;
    IWbemClassObject* obj = nullptr;
    BSTR cn = SysAllocString(cls);
    HRESULT hr = g_svc->GetObject(cn, 0, nullptr, &obj, nullptr);
    SysFreeString(cn);
    Log("GetObject %ls hr=0x%08lX", cls, (unsigned long)hr);
    if (FAILED(hr)) return nullptr;
    for (auto& c : g_classes) if (!c.name) { c.name = cls; c.obj = obj; break; }
    return obj;
}
static std::wstring FirstInstancePath(const wchar_t* cls) {
    std::wstring q = std::wstring(L"SELECT * FROM ") + cls;
    BSTR lang = SysAllocString(L"WQL"); BSTR bq = SysAllocString(q.c_str());
    IEnumWbemClassObject* en = nullptr;
    HRESULT hr = g_svc->ExecQuery(lang, bq, WBEM_FLAG_FORWARD_ONLY, nullptr, &en);
    SysFreeString(lang); SysFreeString(bq);
    std::wstring path;
    if (en) {
        IWbemClassObject* o = nullptr; ULONG got = 0;
        if (SUCCEEDED(en->Next(5000, 1, &o, &got)) && got) {
            VARIANT v; VariantInit(&v);
            if (SUCCEEDED(o->Get(L"__PATH", 0, &v, nullptr, nullptr)) && v.vt == VT_BSTR)
                path = v.bstrVal;
            VariantClear(&v); o->Release();
        }
        en->Release();
    }
    Log("instance %ls hr=0x%08lX found=%d", cls, (unsigned long)hr, path.empty() ? 0 : 1);
    return path;
}
// Call a WMI method with up to two integer inputs (VT_I4, proven);
// optionally read one integer output property.
static HRESULT CallInt(const std::wstring& path, const wchar_t* cls, const wchar_t* method,
                       const wchar_t* in1Name, long in1, const wchar_t* in2Name, long in2,
                       const wchar_t* outName, long* outVal) {
    if (!g_svc || path.empty()) return E_FAIL;
    IWbemClassObject* classObj = GetClassObj(cls);
    if (!classObj) return E_FAIL;
    IWbemClassObject* inDef = nullptr;
    classObj->GetMethod(method, 0, &inDef, nullptr);
    IWbemClassObject* in = nullptr;
    if (inDef) inDef->SpawnInstance(0, &in);
    auto put = [&](const wchar_t* name, long val) {
        if (!in || !name) return;
        VARIANT v; VariantInit(&v); v.vt = VT_I4; v.lVal = val;
        HRESULT phr = in->Put(name, 0, &v, 0);
        if (FAILED(phr)) { v.vt = VT_UI4; v.ulVal = (unsigned long)val; in->Put(name, 0, &v, 0); }
    };
    put(in1Name, in1); put(in2Name, in2);
    IWbemClassObject* out = nullptr;
    BSTR mn = SysAllocString(method);
    HRESULT hr = g_svc->ExecMethod((BSTR)path.c_str(), mn, 0, nullptr, in, &out, nullptr);
    SysFreeString(mn);
    if (outVal) *outVal = -1;
    if (out && outName) {
        VARIANT d; VariantInit(&d);
        if (SUCCEEDED(out->Get(outName, 0, &d, nullptr, nullptr)) && outVal) {
            if (d.vt == VT_I4) *outVal = d.lVal;
            else if (d.vt == VT_UI4) *outVal = (long)d.ulVal;
            else if (d.vt == VT_I2) *outVal = d.iVal;
            else if (d.vt == VT_UI1) *outVal = d.bVal;
        }
        VariantClear(&d);
    }
    if (out) out->Release();
    if (in) in->Release();
    if (inDef) inDef->Release();
    return hr;
}
static long GetMode(HRESULT* hrOut = nullptr) {
    long v = -1;
    HRESULT hr = CallInt(g_gamezonePath, L"LENOVO_GAMEZONE_DATA", L"GetSmartFanMode",
                         nullptr, 0, nullptr, 0, L"Data", &v);
    if (hrOut) *hrOut = hr;
    return SUCCEEDED(hr) ? v : -1;
}
static HRESULT SetMode(long mode) {
    HRESULT hr = CallInt(g_gamezonePath, L"LENOVO_GAMEZONE_DATA", L"SetSmartFanMode",
                         L"Data", mode, nullptr, 0, nullptr, nullptr);
    Log("SetSmartFanMode(%ld) hr=0x%08lX", mode, (unsigned long)hr);
    return hr;
}
static long GetFeature(unsigned long id, HRESULT* hrOut = nullptr) {
    long v = -1;
    HRESULT hr = CallInt(g_otherPath, L"LENOVO_OTHER_METHOD", L"GetFeatureValue",
                         L"IDs", (long)id, nullptr, 0, L"value", &v);
    if (hrOut) *hrOut = hr;
    return SUCCEEDED(hr) ? v : -1;
}
static HRESULT SetFeature(unsigned long id, long val, const char* label) {
    HRESULT hr = CallInt(g_otherPath, L"LENOVO_OTHER_METHOD", L"SetFeatureValue",
                         L"IDs", (long)id, L"value", val, nullptr, nullptr);
    Log("SetFeatureValue %s 0x%08lX = %ld hr=0x%08lX", label, id, val, (unsigned long)hr);
    return hr;
}
// Raw Fan_Get_Table output sizes/types from the last read (probe:
// every Fan_Set_Table format was rejected with 0x80041008 on the
// device, including writing the unchanged curve back, so log exactly
// what Get returns to find the size/type Set expects).
static long g_fanTableSize = -1, g_sensorTableSize = -1;
static long g_fanArrCount = -1, g_sensorArrCount = -1;
// Fan curve table (read-only). Returns false if unavailable.
static bool ReadFanTable(std::vector<long>& fan, std::vector<long>& sensor,
                         bool verboseRaw = false) {
    if (!g_svc || g_fanPath.empty()) return false;
    IWbemClassObject* classObj = GetClassObj(L"LENOVO_FAN_METHOD");
    if (!classObj) return false;
    IWbemClassObject* inDef = nullptr;
    classObj->GetMethod(L"Fan_Get_Table", 0, &inDef, nullptr);
    if (!inDef) return false;
    IWbemClassObject* in = nullptr;
    inDef->SpawnInstance(0, &in);
    if (in) {
        auto putByte = [&](const wchar_t* name) {
            VARIANT v; VariantInit(&v); v.vt = VT_UI1; v.bVal = 0;
            if (FAILED(in->Put(name, 0, &v, 0))) { v.vt = VT_I4; v.lVal = 0; in->Put(name, 0, &v, 0); }
        };
        putByte(L"FanID"); putByte(L"SensorID");
    }
    IWbemClassObject* out = nullptr;
    BSTR mn = SysAllocString(L"Fan_Get_Table");
    HRESULT hr = g_svc->ExecMethod((BSTR)g_fanPath.c_str(), mn, 0, nullptr, in, &out, nullptr);
    SysFreeString(mn);
    Log("Fan_Get_Table hr=0x%08lX instance=%s", (unsigned long)hr,
        ToUtf8(g_fanPath.c_str()).c_str());
    bool ok = false;
    if (SUCCEEDED(hr) && out) {
        auto readSize = [&](const wchar_t* name) -> long {
            VARIANT v; VariantInit(&v);
            long r = -1;
            HRESULT ghr = out->Get(name, 0, &v, nullptr, nullptr);
            if (SUCCEEDED(ghr)) {
                if (v.vt == VT_I4) r = v.lVal;
                else if (v.vt == VT_UI4) r = (long)v.ulVal;
                else if (v.vt == VT_I2) r = v.iVal;
                else if (v.vt == VT_UI2) r = v.uiVal;
                else if (v.vt == VT_UI1) r = v.bVal;
            }
            if (verboseRaw)
                Log("fan raw %s: get hr=0x%08lX vt=0x%04X value=%ld",
                    ToUtf8(name).c_str(), (unsigned long)ghr, (unsigned)v.vt, r);
            VariantClear(&v);
            return r;
        };
        g_fanTableSize = readSize(L"FanTableSize");
        g_sensorTableSize = readSize(L"SensorTableSize");
        auto readArr = [&](const wchar_t* name, std::vector<long>& dst) {
            VARIANT v; VariantInit(&v);
            HRESULT ghr = out->Get(name, 0, &v, nullptr, nullptr);
            if (FAILED(ghr)) {
                if (verboseRaw)
                    Log("fan raw %s: get hr=0x%08lX vt=0x%04X (no array)",
                        ToUtf8(name).c_str(), (unsigned long)ghr, (unsigned)v.vt);
                VariantClear(&v);
                return;
            }
            if ((v.vt & VT_ARRAY) && v.parray) {
                long lo = 0, hi = -1;
                SafeArrayGetLBound(v.parray, 1, &lo);
                SafeArrayGetUBound(v.parray, 1, &hi);
                if (verboseRaw)
                    Log("fan raw %s: vt=0x%04X elemVt=0x%04X dims=%u elemSize=%lu lbound=%ld ubound=%ld count=%ld",
                        ToUtf8(name).c_str(), (unsigned)v.vt,
                        (unsigned)(v.vt & VT_TYPEMASK),
                        (unsigned)SafeArrayGetDim(v.parray),
                        (unsigned long)SafeArrayGetElemsize(v.parray),
                        lo, hi, hi >= lo ? hi - lo + 1 : 0);
                for (long i = lo; i <= hi; i++) {
                    long val = 0;
                    VARTYPE et = v.vt & VT_TYPEMASK;
                    if (et == VT_UI1) { unsigned char b; if (SUCCEEDED(SafeArrayGetElement(v.parray, &i, &b))) val = b; }
                    else if (et == VT_I2 || et == VT_UI2) { short s; if (SUCCEEDED(SafeArrayGetElement(v.parray, &i, &s))) val = s; }
                    else { long l; if (SUCCEEDED(SafeArrayGetElement(v.parray, &i, &l))) val = l; }
                    dst.push_back(val);
                }
            }
            VariantClear(&v);
        };
        readArr(L"FanTable", fan);
        readArr(L"SensorTable", sensor);
        g_fanArrCount = (long)fan.size();
        g_sensorArrCount = (long)sensor.size();
        if (verboseRaw)
            Log("fan raw summary: FanTableSize=%ld SensorTableSize=%ld fanCount=%ld sensorCount=%ld",
                g_fanTableSize, g_sensorTableSize, g_fanArrCount, g_sensorArrCount);
        ok = !fan.empty();
    }
    if (out) out->Release();
    if (in) in->Release();
    inDef->Release();
    return ok;
}
// Write fan curve table. The declared in-param is CIM 8209 (uint8
// array), but on the device Fan_Set_Table with a 10-byte percent
// array failed with WBEM_E_INVALID_PARAMETER (0x80041008) and the
// readback never changed. Fan_Get_Table returns a uint32 array
// (CIM 8211) of percents. LENOVO_FAN_TABLE_DATA describes RPM
// tables (max 5200, step 100), Fan_Id=1, Sensor_ID=4. The exact
// Set format on Legion Go is unknown, so ApplyFanCurve probes the
// variants below in order and trusts only a matching readback.
struct FanVariant {
    const char* name;
    VARTYPE vt;                  // element type
    std::vector<long> vals;
};
static std::vector<FanVariant> BuildFanVariants(const int curve[10],
                                                const int sensor[10]) {
    std::vector<FanVariant> out;
    // Exact size reported by Fan_Get_Table, if it is not 10: try that
    // length first (percent bytes, padded with last / truncated).
    {
        long exact = g_fanTableSize > 0 ? g_fanTableSize : g_fanArrCount;
        if (exact > 0 && exact != 10 && exact <= 64) {
            std::vector<long> v;
            for (long i = 0; i < exact; i++)
                v.push_back(curve[i < 10 ? i : 9]);
            char nm[48];
            snprintf(nm, sizeof(nm), "ui8x%ld-pct-exactsize", exact);
            // name must outlive the variant: leak a copy deliberately
            char* keep = _strdup(nm);
            out.push_back({keep, VT_UI1, v});
            Log("fan variant %s added from Fan_Get_Table size probe", keep);
        }
    }
    auto pct = [&](int n, long pad) {
        std::vector<long> v;
        for (int i = 0; i < 10; i++) v.push_back(curve[i]);
        while ((int)v.size() < n) v.push_back(pad < 0 ? curve[9] : pad);
        return v;
    };
    auto rpm = [&]() {
        std::vector<long> v;
        for (int i = 0; i < 10; i++) {
            long r = (curve[i] * 5200L / 100 + 50) / 100 * 100; // step 100
            v.push_back(r);
        }
        return v;
    };
    auto rpm100 = [&]() {
        std::vector<long> v;
        for (int i = 0; i < 10; i++) v.push_back(curve[i] * 52 / 100);
        return v;
    };
    auto header = [&](long a, long b) {
        std::vector<long> v{a, b};
        for (int i = 0; i < 10; i++) v.push_back(curve[i]);
        return v;
    };
    auto lenPrefix = [&]() {
        std::vector<long> v{10};
        for (int i = 0; i < 10; i++) v.push_back(curve[i]);
        return v;
    };
    auto curveSensor = [&]() {
        std::vector<long> v;
        for (int i = 0; i < 10; i++) v.push_back(curve[i]);
        for (int i = 0; i < 10; i++) v.push_back(sensor[i]);
        return v;
    };
    auto pairs = [&]() {
        std::vector<long> v;
        for (int i = 0; i < 10; i++) { v.push_back(sensor[i]); v.push_back(curve[i]); }
        return v;
    };
    // v0.3.6 packed Method-6 structure (LLG_Dev_scripts
    // wmi_interface.md; Linux lenovo-wmi-fan-method RFC): firmware
    // expects FanID, SensorID, u32 fanTableSize, u16 fanValues[10],
    // 0x00 separator, u32 sensorTableSize, u16 sensorTemps[10],
    // 0x00 terminator = 52 bytes in the uint8 array. Example reset
    // buffer curve 44 48 55 60 71 79 87 87 100 100, sensors 10..100.
    auto packed = [&](long fanId, long sensorId, bool separator) {
        std::vector<long> v{fanId, sensorId};
        auto u32 = [&](long x){ for(int k=0;k<4;k++) v.push_back((x>>(8*k))&0xFF); };
        auto u16 = [&](long x){ v.push_back(x&0xFF); v.push_back((x>>8)&0xFF); };
        u32(10);
        for (int i = 0; i < 10; i++) u16(curve[i]);
        if (separator) v.push_back(0);
        u32(10);
        for (int i = 0; i < 10; i++) u16(sensor[i]);
        v.push_back(0); // terminator, as in example buffer
        return v;
    };
    // v0.3.7: BMOF declares [in,Max(64)] uint8 FanTable[] and the
    // 52-byte packed buffer was still rejected (0x80041008), so the
    // WMI provider may require exactly 64 bytes. Padded variants go
    // first; zero pad, then no-separator zero pad, then 0xFF pad.
    auto pad64 = [](std::vector<long> v, long fill) {
        while ((int)v.size() < 64) v.push_back(fill);
        return v;
    };
    // v0.3.8: GoTweaks (corando98/GoTweaks, MIT) LenovoWMIService
    // .SetFanCurve layout, reimplemented: 64-byte FanTable,
    // [0]=1 table mode custom, [1]=0 fan id, [2..5]=0 u32,
    // [6..25]=10 x u16 speeds %, [26..63]=zero padding.
    // No sensor temps. Their doc: firmware rejects other sizes.
    auto gotweaks64 = [&]() {
        std::vector<long> v{1, 0, 0, 0, 0, 0};
        for (int i = 0; i < 10; i++) {
            v.push_back(curve[i] & 0xFF);
            v.push_back((curve[i] >> 8) & 0xFF);
        }
        while ((int)v.size() < 64) v.push_back(0);
        return v;
    };
    out.push_back({"gotweaks64", VT_UI1, gotweaks64()});
    out.push_back({"packed64-v1", VT_UI1, pad64(packed(0, 0, true), 0)});
    out.push_back({"packed64-v2-nosep", VT_UI1, pad64(packed(0, 0, false), 0)});
    out.push_back({"packed64-ff", VT_UI1, pad64(packed(0, 0, true), 0xFF)});
    out.push_back({"packed-v1", VT_UI1, packed(0, 0, true)});
    out.push_back({"packed-v2-nosep", VT_UI1, packed(0, 0, false)});
    out.push_back({"packed-v3-hdr14", VT_UI1, packed(1, 4, true)});
    out.push_back({"ui8x10-pct",    VT_UI1, pct(10, 0)});
    out.push_back({"ui16x10-pct",   VT_UI2, pct(10, 0)});
    out.push_back({"i32x10-pct",    VT_I4,  pct(10, 0)});
    out.push_back({"ui32x10-pct",   VT_UI4, pct(10, 0)});
    out.push_back({"ui16x10-rpm",   VT_UI2, rpm()});
    out.push_back({"ui8x10-rpm100", VT_UI1, rpm100()});
    out.push_back({"ui8x12-hdr00",  VT_UI1, header(0, 0)});
    out.push_back({"ui8x12-hdr14",  VT_UI1, header(1, 4)});
    out.push_back({"ui8x11-len",    VT_UI1, lenPrefix()});
    out.push_back({"ui8x16-zero",   VT_UI1, pct(16, 0)});
    out.push_back({"ui8x16-last",   VT_UI1, pct(16, -1)});
    out.push_back({"ui16x16-zero",  VT_UI2, pct(16, 0)});
    out.push_back({"ui8x20-zero",   VT_UI1, pct(20, 0)});
    out.push_back({"ui16x20-zero",  VT_UI2, pct(20, 0)});
    out.push_back({"ui8x20-curve+sensor", VT_UI1, curveSensor()});
    out.push_back({"ui8x20-pairs",  VT_UI1, pairs()});
    return out;
}
// One Fan_Set_Table call with a specific array format. Logs put/exec.
static HRESULT WriteFanVariant(const FanVariant& var) {
    if (!g_svc || g_fanPath.empty()) return E_FAIL;
    IWbemClassObject* classObj = GetClassObj(L"LENOVO_FAN_METHOD");
    if (!classObj) return E_FAIL;
    IWbemClassObject* inDef = nullptr;
    HRESULT gmhr = classObj->GetMethod(L"Fan_Set_Table", 0, &inDef, nullptr);
    if (!inDef) { Log("Fan_Set_Table: no in-params definition gmhr=0x%08lX", (unsigned long)gmhr); return E_FAIL; }
    IWbemClassObject* in = nullptr;
    HRESULT sphr = inDef->SpawnInstance(0, &in);
    static bool spawnLogged = false;
    if (!spawnLogged) {
        spawnLogged = true;
        Log("Fan_Set_Table in-params spawned from class definition (GetMethod hr=0x%08lX SpawnInstance hr=0x%08lX) - same pattern as working SetFeatureValue",
            (unsigned long)gmhr, (unsigned long)sphr);
    }
    if (!in) { inDef->Release(); return E_FAIL; }
    SAFEARRAYBOUND bound{(ULONG)var.vals.size(), 0};
    SAFEARRAY* sa = SafeArrayCreate(var.vt, 1, &bound);
    if (!sa) { in->Release(); inDef->Release(); return E_OUTOFMEMORY; }
    for (long i = 0; i < (long)var.vals.size(); i++) {
        long val = var.vals[i];
        HRESULT phr = E_FAIL;
        switch (var.vt) {
            case VT_UI1: { unsigned char b = (unsigned char)val;
                           phr = SafeArrayPutElement(sa, &i, &b); break; }
            case VT_UI2: { unsigned short s = (unsigned short)val;
                           phr = SafeArrayPutElement(sa, &i, &s); break; }
            case VT_UI4: { unsigned long l = (unsigned long)val;
                           phr = SafeArrayPutElement(sa, &i, &l); break; }
            default:     { long l = val;
                           phr = SafeArrayPutElement(sa, &i, &l); break; }
        }
        if (FAILED(phr)) Log("fan variant %s SafeArrayPutElement[%ld] hr=0x%08lX",
                             var.name, i, (unsigned long)phr);
    }
    VARIANT v; VariantInit(&v);
    v.vt = VT_ARRAY | var.vt;
    v.parray = sa;
    HRESULT phr = in->Put(L"FanTable", 0, &v, 0);
    VariantClear(&v); // frees the SAFEARRAY
    IWbemClassObject* out = nullptr;
    BSTR mn = SysAllocString(L"Fan_Set_Table");
    HRESULT hr = g_svc->ExecMethod((BSTR)g_fanPath.c_str(), mn, 0, nullptr, in, &out, nullptr);
    SysFreeString(mn);
    std::string vals;
    for (size_t i = 0; i < var.vals.size(); i++) {
        char b[16]; snprintf(b, sizeof(b), "%s%ld", i ? " " : "", var.vals[i]);
        vals += b;
    }
    Log("fan variant %s put hr=0x%08lX exec hr=0x%08lX instance=%s vals=[%s]",
        var.name, (unsigned long)phr, (unsigned long)hr,
        ToUtf8(g_fanPath.c_str()).c_str(), vals.c_str());
    if (out) out->Release();
    in->Release();
    inDef->Release();
    return FAILED(phr) ? phr : hr;
}
// Remember the variant that worked (lunacontrol.ini [fan] variant=)
// so later applies try it first instead of probing from scratch.
static std::string FanVariantFromIni() {
    std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
    char buf[64] = {};
    GetPrivateProfileStringA("fan", "variant", "", buf, sizeof(buf),
                             ToUtf8(ini.c_str()).c_str());
    return buf;
}
static void FanVariantToIni(const char* name) {
    std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
    WritePrivateProfileStringA("fan", "variant", name, ToUtf8(ini.c_str()).c_str());
    Log("fan variant %s saved to ini", name);
}
static std::string FanGateFromIni() {
    std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
    char buf[64] = {};
    GetPrivateProfileStringA("fan", "gate", "", buf, sizeof(buf),
                             ToUtf8(ini.c_str()).c_str());
    return buf;
}
static void FanGateToIni(const char* name) {
    std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
    WritePrivateProfileStringA("fan", "gate", name, ToUtf8(ini.c_str()).c_str());
    Log("fan gate %s saved to ini", name);
}
static void FanIniClear(const char* key) {
    std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
    WritePrivateProfileStringA("fan", key, nullptr, ToUtf8(ini.c_str()).c_str());
    Log("fan ini key %s cleared", key);
}
static bool WmiInit() {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    IWbemLocator* loc = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_IWbemLocator, (void**)&loc);
    if (SUCCEEDED(hr)) {
        BSTR ns = SysAllocString(L"ROOT\\WMI");
        hr = loc->ConnectServer(ns, nullptr, nullptr, nullptr, 0, nullptr, nullptr, &g_svc);
        SysFreeString(ns); loc->Release();
    }
    Log("WMI connect hr=0x%08lX", (unsigned long)hr);
    if (!g_svc) return false;
    CoSetProxyBlanket(g_svc, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr,
                      RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
    g_gamezonePath = FirstInstancePath(L"LENOVO_GAMEZONE_DATA");
    g_otherPath = FirstInstancePath(L"LENOVO_OTHER_METHOD");
    g_fanPath = FirstInstancePath(L"LENOVO_FAN_METHOD");
    return !g_gamezonePath.empty() && !g_otherPath.empty();
}

// ---------- power scheme (EPP / CPU boost) ----------
static bool ReadPowerSetting(const GUID& setting, DWORD* value) {
    GUID* scheme = nullptr;
    if (PowerGetActiveScheme(nullptr, &scheme) != ERROR_SUCCESS || !scheme) return false;
    DWORD v = 0xFFFFFFFF;
    DWORD err = PowerReadACValueIndex(nullptr, scheme, &SUB_PROCESSOR, &setting, &v);
    if (err != ERROR_SUCCESS)
        err = PowerReadDCValueIndex(nullptr, scheme, &SUB_PROCESSOR, &setting, &v);
    LocalFree(scheme);
    if (err != ERROR_SUCCESS) { Log("PowerRead err=%lu", err); return false; }
    *value = v;
    return true;
}
static bool WritePowerSetting(const GUID& setting, DWORD value, const char* label) {
    GUID* scheme = nullptr;
    if (PowerGetActiveScheme(nullptr, &scheme) != ERROR_SUCCESS || !scheme) {
        Log("%s: PowerGetActiveScheme failed", label);
        return false;
    }
    DWORD e1 = PowerWriteACValueIndex(nullptr, scheme, &SUB_PROCESSOR, &setting, value);
    DWORD e2 = PowerWriteDCValueIndex(nullptr, scheme, &SUB_PROCESSOR, &setting, value);
    DWORD e3 = PowerSetActiveScheme(nullptr, scheme);
    Log("%s write %lu: AC err=%lu DC err=%lu activate err=%lu", label, value, e1, e2, e3);
    LocalFree(scheme);
    return e1 == ERROR_SUCCESS && e2 == ERROR_SUCCESS;
}

// ---------- CPU thread limit / core parking (v2.0.0) ----------
// CPMINCORES=CPMAXCORES=percent of logical processors allowed
// unparked. 100% = no limit. Reversible, immediate via
// PowerSetActiveScheme inside WritePowerSetting.
static int LogicalProcessors() {
    SYSTEM_INFO si{}; GetSystemInfo(&si);
    int n = (int)si.dwNumberOfProcessors;
    return n >= 2 ? n : 2;
}
static int ThreadsToPercent(int threads, int logical) {
    if (threads >= logical) return 100;
    int pct = (threads * 100 + logical / 2) / logical;
    return pct < 1 ? 1 : (pct > 100 ? 100 : pct);
}
// v2.1.3: read AC and DC separately; the effective value is the
// one for the current power source. Previously AC was read and DC
// only on error, so on battery the UI could show the AC value.
static bool ReadPowerSettingAcDc(const GUID& setting, DWORD* ac, DWORD* dc) {
    GUID* scheme = nullptr;
    if (PowerGetActiveScheme(nullptr, &scheme) != ERROR_SUCCESS || !scheme)
        return false;
    DWORD e1 = PowerReadACValueIndex(nullptr, scheme, &SUB_PROCESSOR, &setting, ac);
    DWORD e2 = PowerReadDCValueIndex(nullptr, scheme, &SUB_PROCESSOR, &setting, dc);
    LocalFree(scheme);
    return e1 == ERROR_SUCCESS && e2 == ERROR_SUCCESS;
}
static bool OnAcPower() {
    SYSTEM_POWER_STATUS st{};
    if (!GetSystemPowerStatus(&st)) return true;
    return st.ACLineStatus != 0; // 1 = AC, 255 = unknown -> treat as AC
}
static int ReadCpuThreadsPct() { // CPMAX percent for current source, -1 unknown
    DWORD ac = 0xFFFFFFFF, dc = 0xFFFFFFFF;
    if (!ReadPowerSettingAcDc(GUID_CPMAX, &ac, &dc)) return -1;
    DWORD pct = OnAcPower() ? ac : dc;
    return pct <= 100 ? (int)pct : -1;
}
static int ReadCpuThreads() { // threads count, logical = no limit, -1 unknown
    int pct = ReadCpuThreadsPct();
    if (pct < 0) return -1;
    int logical = LogicalProcessors();
    if (pct >= 100) return logical;
    int t = (pct * logical + 50) / 100;
    return t < 2 ? 2 : t;
}
// v2.1.3: cap semantics. CPMAXCORES is the cap; CPMINCORES is only
// lowered when it would override the cap (Microsoft: CPMAX below
// CPMIN is rounded up to CPMIN internally). The old code forced
// CPMIN=CPMAX, pinning exactly that many logical processors
// unparked even at idle, and activated the scheme between the two
// writes. Now: all four values (min/max x AC/DC) written first,
// one PowerSetActiveScheme, then full readback verification.
static bool WriteCpuThreads(int threads) {
    int logical = LogicalProcessors();
    int pct = ThreadsToPercent(threads, logical);
    GUID* scheme = nullptr;
    if (PowerGetActiveScheme(nullptr, &scheme) != ERROR_SUCCESS || !scheme) {
        Log("cpu threads: PowerGetActiveScheme failed");
        return false;
    }
    DWORD minAc = 0xFFFFFFFF, minDc = 0xFFFFFFFF;
    PowerReadACValueIndex(nullptr, scheme, &SUB_PROCESSOR, &GUID_CPMIN, &minAc);
    PowerReadDCValueIndex(nullptr, scheme, &SUB_PROCESSOR, &GUID_CPMIN, &minDc);
    DWORD newMinAc = (minAc <= 100 && (int)minAc < pct) ? minAc : (DWORD)pct;
    DWORD newMinDc = (minDc <= 100 && (int)minDc < pct) ? minDc : (DWORD)pct;
    if (threads >= logical) { // no limit: lift cap, leave CPMIN alone
        newMinAc = minAc <= 100 ? minAc : 100;
        newMinDc = minDc <= 100 ? minDc : 100;
    }
    DWORD e1 = PowerWriteACValueIndex(nullptr, scheme, &SUB_PROCESSOR, &GUID_CPMIN, newMinAc);
    DWORD e2 = PowerWriteDCValueIndex(nullptr, scheme, &SUB_PROCESSOR, &GUID_CPMIN, newMinDc);
    DWORD e3 = PowerWriteACValueIndex(nullptr, scheme, &SUB_PROCESSOR, &GUID_CPMAX, (DWORD)pct);
    DWORD e4 = PowerWriteDCValueIndex(nullptr, scheme, &SUB_PROCESSOR, &GUID_CPMAX, (DWORD)pct);
    DWORD e5 = PowerSetActiveScheme(nullptr, scheme);
    DWORD bMinAc = 0xFFFFFFFF, bMinDc = 0xFFFFFFFF;
    DWORD bMaxAc = 0xFFFFFFFF, bMaxDc = 0xFFFFFFFF;
    PowerReadACValueIndex(nullptr, scheme, &SUB_PROCESSOR, &GUID_CPMIN, &bMinAc);
    PowerReadDCValueIndex(nullptr, scheme, &SUB_PROCESSOR, &GUID_CPMIN, &bMinDc);
    PowerReadACValueIndex(nullptr, scheme, &SUB_PROCESSOR, &GUID_CPMAX, &bMaxAc);
    PowerReadDCValueIndex(nullptr, scheme, &SUB_PROCESSOR, &GUID_CPMAX, &bMaxDc);
    LocalFree(scheme);
    Log("cpu threads write threads=%d logical=%d pct=%d minAC %lu->%lu minDC %lu->%lu "
        "err min=%lu/%lu max=%lu/%lu activate=%lu readback min=%lu/%lu max=%lu/%lu",
        threads, logical, pct, minAc, newMinAc, minDc, newMinDc,
        e1, e2, e3, e4, e5, bMinAc, bMinDc, bMaxAc, bMaxDc);
    return e1 == ERROR_SUCCESS && e2 == ERROR_SUCCESS &&
           e3 == ERROR_SUCCESS && e4 == ERROR_SUCCESS &&
           e5 == ERROR_SUCCESS &&
           (int)bMaxAc == pct && (int)bMaxDc == pct &&
           (int)bMinAc <= pct && (int)bMinDc <= pct;
}
static void UpdateThreadsLabel(); // defined with UI labels below

// ---------- autostart ----------
static const wchar_t* RUN_KEY = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
// Task Manager stores its on/off choice separately; a Run entry can
// exist (checkbox checked) while Windows never launches it because
// StartupApproved marks it disabled (first byte 0x03). That matches
// the user report "autostart checked but did not start after reboot
// until unticked and ticked again" (v2.4.6).
static const wchar_t* STARTUP_APPROVED_KEY =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";
static std::wstring AutostartEntry() {
    HKEY k; if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_READ, &k) != ERROR_SUCCESS)
        return L"";
    wchar_t buf[1024] = {}; DWORD type = 0, sz = sizeof(buf);
    LONG r = RegQueryValueExW(k, L"LunaControl", nullptr, &type,
                              (BYTE*)buf, &sz);
    RegCloseKey(k);
    return r == ERROR_SUCCESS ? std::wstring(buf) : std::wstring(L"");
}
static bool AutostartEnabled() { return !AutostartEntry().empty(); }
// -1 = no StartupApproved entry (Windows default: allowed),
//  0 = disabled in Task Manager, 1 = allowed.
static int AutostartApprovedState() {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, STARTUP_APPROVED_KEY, 0,
                      KEY_READ, &k) != ERROR_SUCCESS)
        return -1;
    BYTE buf[32] = {}; DWORD type = 0, sz = sizeof(buf);
    LONG r = RegQueryValueExW(k, L"LunaControl", nullptr, &type, buf, &sz);
    RegCloseKey(k);
    if (r != ERROR_SUCCESS || sz == 0) return -1;
    return (buf[0] == 0x03) ? 0 : 1;
}
static bool AutostartApprove() {
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, STARTUP_APPROVED_KEY, 0,
                        nullptr, 0, KEY_SET_VALUE, nullptr, &k,
                        nullptr) != ERROR_SUCCESS)
        return false;
    BYTE buf[12] = {0x02}; // enabled, rest zero (Task Manager format)
    LONG r = RegSetValueExW(k, L"LunaControl", 0, REG_BINARY, buf,
                            sizeof(buf));
    RegCloseKey(k);
    Log("autostart StartupApproved set enabled err=%ld", r);
    return r == ERROR_SUCCESS;
}
static bool SetAutostart(bool on) {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_SET_VALUE, &k) != ERROR_SUCCESS)
        return false;
    LONG r;
    if (on) {
        std::wstring cmd = L"\"" + ExePath() + L"\"";
        r = RegSetValueExW(k, L"LunaControl", 0, REG_SZ,
                           (const BYTE*)cmd.c_str(), (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        r = RegDeleteValueW(k, L"LunaControl");
        if (r == ERROR_FILE_NOT_FOUND) r = ERROR_SUCCESS;
    }
    RegCloseKey(k);
    Log("autostart %s err=%ld", on ? "on" : "off", r);
    if (on && r == ERROR_SUCCESS && AutostartApprovedState() == 0) {
        // Explicit user action (checkbox / auto-setup): clear the
        // Task Manager disable so the entry actually launches.
        bool ok = AutostartApprove();
        Log("autostart was disabled in StartupApproved, re-approved ok=%d",
            ok ? 1 : 0);
        return ok;
    }
    return r == ERROR_SUCCESS;
}
// v2.4.6: reconcile the checkbox with reality at startup. Entry
// present = user intent is on; fix a stale exe path (program moved)
// and a StartupApproved disable, log every step. Returns a status
// string to show, or empty when nothing had to change / it is off.
static std::wstring AutostartReconcile(const char* why) {
    std::wstring entry = AutostartEntry();
    int approved = AutostartApprovedState();
    std::wstring want = L"\"" + ExePath() + L"\"";
    Log("autostart reconcile (%s): entry=%s approved=%d pathOk=%d",
        why, entry.empty() ? "-" : ToUtf8(entry.c_str()).c_str(),
        approved, entry == want ? 1 : 0);
    if (entry.empty()) return L"";
    if (entry != want) {
        bool ok = SetAutostart(true);
        Log("autostart reconcile: stale path rewritten ok=%d", ok ? 1 : 0);
        return ok ? T(L"Путь автозапуска исправлен на текущую папку")
                  : T(L"Ошибка автозапуска");
    }
    if (approved == 0) {
        bool ok = AutostartApprove();
        Log("autostart reconcile: StartupApproved disabled, re-enabled ok=%d",
            ok ? 1 : 0);
        return ok ? T(L"Автозапуск был отключён в Windows — включён обратно")
                  : T(L"Ошибка автозапуска");
    }
    return L"";
}


// ---------- display / sound / radios (v0.3) ----------
// Resolution + refresh via ChangeDisplaySettingsEx; brightness via
// WMI WmiMonitorBrightness(Methods); volume via Core Audio endpoint;
// Wi-Fi radio via wlanapi; Bluetooth radio via bthprops (dynamic).
static const int RES_LIST[4][2] = {{1280,800},{1600,1000},{1920,1200},{2560,1600}};
static int g_curResW = 0, g_curResH = 0, g_curHz = 0;

static bool ReadDisplayMode(int* w, int* h, int* hz) {
    DEVMODEW dm{}; dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm)) return false;
    *w = (int)dm.dmPelsWidth; *h = (int)dm.dmPelsHeight; *hz = (int)dm.dmDisplayFrequency;
    return true;
}
static bool ModeAvailable(int w, int h, int hz) {
    DEVMODEW dm{}; dm.dmSize = sizeof(dm);
    for (DWORD i = 0; EnumDisplaySettingsW(nullptr, i, &dm); i++)
        if ((int)dm.dmPelsWidth == w && (int)dm.dmPelsHeight == h &&
            (int)dm.dmDisplayFrequency == hz) return true;
    return false;
}
static LONG ApplyDisplayMode(int w, int h, int hz) {
    DEVMODEW dm{}; dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm)) return DISP_CHANGE_FAILED;
    dm.dmPelsWidth = (DWORD)w; dm.dmPelsHeight = (DWORD)h;
    dm.dmDisplayFrequency = (DWORD)hz;
    dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY;
    LONG r = ChangeDisplaySettingsExW(nullptr, &dm, nullptr, CDS_UPDATEREGISTRY, nullptr);
    Log("ChangeDisplaySettingsEx %dx%d@%d -> %ld", w, h, hz, r);
    return r;
}

// Brightness (WMI root\WMI, same connection as Lenovo classes).
static std::wstring g_brightPath;
static int ReadBrightness() {
    if (!g_svc) return -1;
    BSTR lang = SysAllocString(L"WQL");
    BSTR q = SysAllocString(L"SELECT * FROM WmiMonitorBrightness");
    IEnumWbemClassObject* en = nullptr;
    HRESULT hr = g_svc->ExecQuery(lang, q, WBEM_FLAG_FORWARD_ONLY, nullptr, &en);
    SysFreeString(lang); SysFreeString(q);
    int val = -1;
    if (en) {
        IWbemClassObject* o = nullptr; ULONG got = 0;
        if (SUCCEEDED(en->Next(5000, 1, &o, &got)) && got) {
            VARIANT v; VariantInit(&v);
            if (SUCCEEDED(o->Get(L"CurrentBrightness", 0, &v, nullptr, nullptr))) {
                if (v.vt == VT_UI1) val = v.bVal;
                else if (v.vt == VT_I4) val = (int)v.lVal;
                else if (v.vt == VT_UI4) val = (int)v.ulVal;
            }
            VariantClear(&v); o->Release();
        }
        en->Release();
    }
    if (val < 0) Log("ReadBrightness failed hr=0x%08lX", (unsigned long)hr);
    return val;
}
static HRESULT WriteBrightness(int val) {
    Log("WriteBrightness %d called", val);
    if (!g_svc) return E_FAIL;
    if (g_brightPath.empty())
        g_brightPath = FirstInstancePath(L"WmiMonitorBrightnessMethods");
    if (g_brightPath.empty()) return E_FAIL;
    IWbemClassObject* classObj = GetClassObj(L"WmiMonitorBrightnessMethods");
    if (!classObj) return E_FAIL;
    IWbemClassObject* inDef = nullptr;
    classObj->GetMethod(L"WmiSetBrightness", 0, &inDef, nullptr);
    if (!inDef) return E_FAIL;
    IWbemClassObject* in = nullptr;
    inDef->SpawnInstance(0, &in);
    if (!in) { inDef->Release(); return E_FAIL; }
    VARIANT t; VariantInit(&t); t.vt = VT_UI4; t.ulVal = 0; // Timeout
    HRESULT p1 = in->Put(L"Timeout", 0, &t, 0);
    if (FAILED(p1)) { t.vt = VT_I4; t.lVal = 0; p1 = in->Put(L"Timeout", 0, &t, 0); }
    VARIANT b; VariantInit(&b); b.vt = VT_UI1; b.bVal = (unsigned char)val;
    HRESULT p2 = in->Put(L"Brightness", 0, &b, 0);
    if (FAILED(p2)) { b.vt = VT_I4; b.lVal = val; p2 = in->Put(L"Brightness", 0, &b, 0); }
    IWbemClassObject* out = nullptr;
    BSTR mn = SysAllocString(L"WmiSetBrightness");
    HRESULT hr = g_svc->ExecMethod((BSTR)g_brightPath.c_str(), mn, 0, nullptr, in, &out, nullptr);
    SysFreeString(mn);
    Log("WmiSetBrightness %d put hr=0x%08lX/0x%08lX exec hr=0x%08lX",
        val, (unsigned long)p1, (unsigned long)p2, (unsigned long)hr);
    if (out) out->Release();
    in->Release(); inDef->Release();
    return hr;
}

// Volume (Core Audio default render endpoint; re-acquired per call so
// device changes are handled).
static const GUID CLSID_MMDevEnum = {0xBCDE0395,0xE52F,0x467C,{0x8E,0x3D,0xC4,0x57,0x92,0x91,0x69,0x2E}};
static const GUID IID_IMMDevEnum  = {0xA95664D2,0x9614,0x4F35,{0xA7,0x46,0xDE,0x8D,0xB6,0x36,0x17,0xE6}};
static const GUID IID_IAudioEPVol = {0x5CDF2C82,0x841E,0x4546,{0x97,0x22,0x0C,0xF7,0x40,0x78,0x22,0x9A}};
static IAudioEndpointVolume* AcquireEndpointVolume(EDataFlow flow, HRESULT* hrOut) {
    IMMDeviceEnumerator* en = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_MMDevEnum, nullptr, CLSCTX_ALL,
                                  IID_IMMDevEnum, (void**)&en);
    if (FAILED(hr) || !en) { if (hrOut) *hrOut = hr; return nullptr; }
    IMMDevice* dev = nullptr;
    hr = en->GetDefaultAudioEndpoint(flow, eMultimedia, &dev);
    en->Release();
    if (FAILED(hr) || !dev) { if (hrOut) *hrOut = hr; return nullptr; }
    IAudioEndpointVolume* vol = nullptr;
    hr = dev->Activate(IID_IAudioEPVol, CLSCTX_ALL, nullptr, (void**)&vol);
    dev->Release();
    if (hrOut) *hrOut = hr;
    return SUCCEEDED(hr) ? vol : nullptr;
}
static IAudioEndpointVolume* AcquireVolume(HRESULT* hrOut) {
    return AcquireEndpointVolume(eRender, hrOut);
}
// Microphone mute (default capture endpoint), state read back.
static bool ReadMicMute(bool* mute) {
    HRESULT hr = S_OK;
    IAudioEndpointVolume* vol = AcquireEndpointVolume(eCapture, &hr);
    if (!vol) { Log("ReadMicMute acquire hr=0x%08lX", (unsigned long)hr); return false; }
    BOOL m = FALSE;
    hr = vol->GetMute(&m);
    vol->Release();
    Log("mic GetMute hr=0x%08lX mute=%d", (unsigned long)hr, m ? 1 : 0);
    if (FAILED(hr)) return false;
    *mute = m != FALSE;
    return true;
}
static bool WriteMicMute(bool mute, bool* actual) {
    HRESULT hr = S_OK;
    IAudioEndpointVolume* vol = AcquireEndpointVolume(eCapture, &hr);
    if (!vol) { Log("WriteMicMute acquire hr=0x%08lX", (unsigned long)hr); return false; }
    hr = vol->SetMute(mute ? TRUE : FALSE, nullptr);
    BOOL m = FALSE;
    HRESULT hr2 = vol->GetMute(&m);
    vol->Release();
    // S_FALSE (1) = already in the desired state, not an error.
    Log("mic SetMute %d hr=0x%08lX%s readback hr=0x%08lX mute=%d",
        mute ? 1 : 0, (unsigned long)hr,
        hr == S_FALSE ? " (already set)" : "",
        (unsigned long)hr2, m ? 1 : 0);
    if (actual) *actual = m != FALSE;
    return SUCCEEDED(hr) && SUCCEEDED(hr2) && (m != FALSE) == mute;
}
static bool ReadVolume(int* pct, bool* mute) {
    HRESULT hr = S_OK;
    IAudioEndpointVolume* vol = AcquireVolume(&hr);
    if (!vol) { Log("ReadVolume acquire hr=0x%08lX", (unsigned long)hr); return false; }
    float scalar = -1; BOOL m = FALSE;
    HRESULT h1 = vol->GetMasterVolumeLevelScalar(&scalar);
    HRESULT h2 = vol->GetMute(&m);
    vol->Release();
    if (FAILED(h1) || scalar < 0) { Log("GetMasterVolumeLevelScalar hr=0x%08lX", (unsigned long)h1); return false; }
    *pct = (int)(scalar * 100.0f + 0.5f);
    *mute = SUCCEEDED(h2) && m;
    return true;
}
static bool WriteVolume(int pct) {
    Log("WriteVolume %d called", pct);
    HRESULT hr = S_OK;
    IAudioEndpointVolume* vol = AcquireVolume(&hr);
    if (!vol) { Log("WriteVolume acquire hr=0x%08lX", (unsigned long)hr); return false; }
    hr = vol->SetMasterVolumeLevelScalar(pct / 100.0f, nullptr);
    vol->Release();
    if (FAILED(hr)) Log("SetMasterVolumeLevelScalar %d hr=0x%08lX", pct, (unsigned long)hr);
    return SUCCEEDED(hr);
}
static bool WriteMute(bool mute) {
    HRESULT hr = S_OK;
    IAudioEndpointVolume* vol = AcquireVolume(&hr);
    if (!vol) { Log("WriteMute acquire hr=0x%08lX", (unsigned long)hr); return false; }
    hr = vol->SetMute(mute ? TRUE : FALSE, nullptr);
    vol->Release();
    // S_FALSE (1) = already in the desired state, not an error.
    Log("SetMute %d hr=0x%08lX%s", mute ? 1 : 0, (unsigned long)hr,
        hr == S_FALSE ? " (already set)" : "");
    return SUCCEEDED(hr);
}

// Wi-Fi radio via wlanapi. State = software radio state of first phy
// of first interface; set applies to every interface/phy.
static bool WifiOpen(HANDLE* h) {
    DWORD ver = 0;
    DWORD err = WlanOpenHandle(2, nullptr, &ver, h);
    if (err != ERROR_SUCCESS) { Log("WlanOpenHandle err=%lu", err); return false; }
    return true;
}
static bool ReadWifi(bool* on) {
    HANDLE h = nullptr;
    if (!WifiOpen(&h)) return false;
    PWLAN_INTERFACE_INFO_LIST list = nullptr;
    DWORD err = WlanEnumInterfaces(h, nullptr, &list);
    bool ok = false;
    if (err == ERROR_SUCCESS && list && list->dwNumberOfItems > 0) {
        PVOID data = nullptr; DWORD size = 0;
        err = WlanQueryInterface(h, &list->InterfaceInfo[0].InterfaceGuid,
                                 wlan_intf_opcode_radio_state, nullptr,
                                 &size, &data, nullptr);
        if (err == ERROR_SUCCESS && data) {
            auto* states = (WLAN_RADIO_STATE*)data;
            if (states->dwNumberOfPhys > 0) {
                *on = states->PhyRadioState[0].dot11SoftwareRadioState == dot11_radio_state_on;
                ok = true;
            }
            WlanFreeMemory(data);
        } else Log("WlanQueryInterface radio_state err=%lu", err);
    } else Log("WlanEnumInterfaces err=%lu items=%lu", err,
                 list ? list->dwNumberOfItems : 0);
    if (list) WlanFreeMemory(list);
    WlanCloseHandle(h, nullptr);
    return ok;
}
static bool WriteWifi(bool on) {
    Log("WriteWifi on=%d called", on ? 1 : 0);
    HANDLE h = nullptr;
    if (!WifiOpen(&h)) return false;
    PWLAN_INTERFACE_INFO_LIST list = nullptr;
    DWORD err = WlanEnumInterfaces(h, nullptr, &list);
    bool anyOk = false;
    if (err == ERROR_SUCCESS && list) {
        for (DWORD i = 0; i < list->dwNumberOfItems; i++) {
            GUID* guid = &list->InterfaceInfo[i].InterfaceGuid;
            // Query phy count first; fall back to phy 0.
            DWORD phys = 1;
            PVOID data = nullptr; DWORD size = 0;
            if (WlanQueryInterface(h, guid, wlan_intf_opcode_radio_state, nullptr,
                                   &size, &data, nullptr) == ERROR_SUCCESS && data) {
                phys = ((WLAN_RADIO_STATE*)data)->dwNumberOfPhys;
                if (phys == 0) phys = 1;
                WlanFreeMemory(data);
            }
            for (DWORD phy = 0; phy < phys; phy++) {
                WLAN_PHY_RADIO_STATE st{};
                st.dwPhyIndex = phy;
                st.dot11SoftwareRadioState = on ? dot11_radio_state_on : dot11_radio_state_off;
                st.dot11HardwareRadioState = st.dot11SoftwareRadioState;
                err = WlanSetInterface(h, guid, wlan_intf_opcode_radio_state,
                                       sizeof(st), &st, nullptr);
                Log("WlanSetInterface radio phy=%lu on=%d err=%lu", phy, on ? 1 : 0, err);
                if (err == ERROR_SUCCESS) anyOk = true;
            }
        }
    } else Log("WriteWifi WlanEnumInterfaces err=%lu", err);
    if (list) WlanFreeMemory(list);
    WlanCloseHandle(h, nullptr);
    return anyOk;
}

static HWND g_hwnd = nullptr; // defined here, used by BT consent init

// Bluetooth radio via bthprops.cpl, loaded dynamically.
// BluetoothIsConnectable doubles as radio-on indicator: when the
// radio is off it returns FALSE. Enable/disable via
// BluetoothEnableRadio on the first radio handle.
struct BtFindParams { DWORD dwSize; };
typedef HANDLE (WINAPI* BtFindFirstFn)(BtFindParams*, HANDLE*);
typedef BOOL (WINAPI* BtFindCloseFn)(HANDLE);
typedef BOOL (WINAPI* BtIsConnectableFn)(HANDLE);
typedef BOOL (WINAPI* BtEnableRadioFn)(HANDLE, BOOL);
struct BtApi {
    HMODULE dll = nullptr;
    BtFindFirstFn findFirst = nullptr;
    BtFindCloseFn findClose = nullptr;
    BtIsConnectableFn isConnectable = nullptr;
    BtEnableRadioFn enableRadio = nullptr;
    bool tried = false;
};
static BtApi g_bt;
static bool BtLoad() {
    if (g_bt.tried) return g_bt.dll != nullptr;
    g_bt.tried = true;
    g_bt.dll = LoadLibraryW(L"bthprops.cpl");
    if (!g_bt.dll) { Log("LoadLibrary bthprops.cpl err=%lu", GetLastError()); return false; }
    g_bt.findFirst = (BtFindFirstFn)GetProcAddress(g_bt.dll, "BluetoothFindFirstRadio");
    g_bt.findClose = (BtFindCloseFn)GetProcAddress(g_bt.dll, "BluetoothFindRadioClose");
    g_bt.isConnectable = (BtIsConnectableFn)GetProcAddress(g_bt.dll, "BluetoothIsConnectable");
    g_bt.enableRadio = (BtEnableRadioFn)GetProcAddress(g_bt.dll, "BluetoothEnableRadio");
    Log("bthprops loaded: find=%d close=%d conn=%d enable=%d",
        g_bt.findFirst != nullptr, g_bt.findClose != nullptr,
        g_bt.isConnectable != nullptr, g_bt.enableRadio != nullptr);
    return g_bt.dll != nullptr; // enable via SetupAPI, export may be absent
}
static HANDLE BtFirstRadio(bool quiet = false) {
    if (!BtLoad()) return nullptr;
    BtFindParams params{sizeof(params)};
    HANDLE radio = nullptr;
    HANDLE find = g_bt.findFirst(&params, &radio);
    if (!find) {
        if (!quiet) Log("BluetoothFindFirstRadio failed err=%lu", GetLastError());
        return nullptr;
    }
    if (g_bt.findClose) g_bt.findClose(find);
    return radio; // caller CloseHandle
}

// Bluetooth toggle via BTH radio IOCTL (v0.3.9). Approach from
// Nefarius.Utilities.Bluetooth (MIT, used by HandheldCompanion):
// DeviceIoControl on the host-radio handle with
// CTL_CODE(FILE_DEVICE_BLUETOOTH=0x41, 0x461, METHOD_BUFFERED,
// FILE_ANY_ACCESS), DWORD payload 2 = enable, 4 = disable. Same
// effect as the Windows quick-settings switch; no package identity
// or consent prompt needed. Handle from BluetoothFindFirstRadio
// when the radio is on; when off that fails, so open the radio
// device interface {92383b0e-f90e-4ac9-8d44-8c2d0d0ebda2} directly.
static const DWORD IOCTL_BTH_SET_RADIO_STATE_LOCAL =
    (0x41u << 16) | (0x461u << 2); // 0x411184
static const GUID GUID_BTH_RADIO_INTERFACE_LOCAL =
    {0x92383b0e,0xf90e,0x4ac9,{0x8d,0x44,0x8c,0x2d,0x0d,0x0e,0xbd,0xa2}};
static HANDLE BtOpenRadioInterface(bool verbose = false) {
    HDEVINFO set = SetupDiGetClassDevsW(&GUID_BTH_RADIO_INTERFACE_LOCAL,
        nullptr, nullptr, DIGCF_DEVICEINTERFACE | DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) {
        if (verbose) Log("bt ioctl: SetupDiGetClassDevs interface err=%lu", GetLastError());
        return nullptr;
    }
    HANDLE h = nullptr;
    for (DWORD i = 0;; i++) {
        SP_DEVICE_INTERFACE_DATA ifd{}; ifd.cbSize = sizeof(ifd);
        if (!SetupDiEnumDeviceInterfaces(set, nullptr,
                &GUID_BTH_RADIO_INTERFACE_LOCAL, i, &ifd)) break;
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &ifd, nullptr, 0, &need, nullptr);
        if (!need) continue;
        auto* det = (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)malloc(need);
        if (!det) break;
        det->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (SetupDiGetDeviceInterfaceDetailW(set, &ifd, det, need, nullptr,
                                             nullptr)) {
            if (verbose) Log("bt ioctl: radio interface path='%s'",
                ToUtf8(det->DevicePath).c_str());
            h = CreateFileW(det->DevicePath,
                    GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) {
                if (verbose) Log("bt ioctl: CreateFile interface err=%lu", GetLastError());
                h = nullptr;
            }
        }
        free(det);
        if (h) break;
    }
    SetupDiDestroyDeviceInfoList(set);
    if (!h && verbose) Log("bt ioctl: radio interface not found/openable");
    return h;
}
// True if a host radio is currently enumerated (radio on).
static bool BtRadioEnumerated() {
    HANDLE radio = BtFirstRadio(true);
    if (!radio) return false;
    CloseHandle(radio);
    return true;
}
static bool WriteBluetoothIoctl(bool on) {
    HANDLE h = BtFirstRadio();
    const char* src = "findFirst";
    if (!h) { h = BtOpenRadioInterface(true); src = "interface"; }
    if (!h) {
        Log("bt ioctl: no radio handle (on=%d)", on ? 1 : 0);
        return false;
    }
    DWORD payload = on ? 2 : 4;
    DWORD returned = 0;
    BOOL ok = DeviceIoControl(h, IOCTL_BTH_SET_RADIO_STATE_LOCAL,
        &payload, sizeof(payload), nullptr, 0, &returned, nullptr);
    DWORD err = ok ? ERROR_SUCCESS : GetLastError();
    Log("bt ioctl setRadioState on=%d payload=%lu handle=%s ok=%d err=%lu",
        on ? 1 : 0, payload, src, ok ? 1 : 0, err);
    CloseHandle(h);
    if (!ok) return false;
    // Verify: radio enumeration appears/disappears with the switch.
    for (int i = 0; i < 12; i++) {
        Sleep(250);
        if (BtRadioEnumerated() == on) {
            Log("bt ioctl verified on=%d after %d ms", on ? 1 : 0, (i + 1) * 250);
            return true;
        }
    }
    Log("bt ioctl: state not verified within 3 s (want on=%d)", on ? 1 : 0);
    return false;
}
// Bluetooth toggle via SetupAPI: BluetoothEnableRadio export is not
// present on this Windows build (log: enable=0), so enable/disable
// the physical radio device node (admin rights already held).
// Radio = present device of class Bluetooth whose hardware IDs start
// with USB\ (internal RZ616 radio is a USB device); fallback: first
// Bluetooth-class device with "Adapter" in description. All
// candidates are logged so a wrong pick is visible in the log.
static const GUID GUID_DEVCLASS_BT_LOCAL =
    {0xe0cbf06c,0xcd8b,0x4647,{0xbb,0x8a,0x26,0x3b,0x43,0xf0,0xf9,0x74}};

static std::string g_btCandidates;   // last enumeration, dumped once on total failure
static int g_btCandidateCount = 0;
static int g_btLastPath = 0;         // 0 none, 1 MI_00 device, 2 parent composite
static std::wstring g_btParentId;    // parent instance id that last succeeded
static bool g_btExplicitOffSession = false; // user turned BT off manually this run (v1.7.1)
static bool BtDeviceProp(HDEVINFO set, SP_DEVINFO_DATA* dev, DWORD prop,
                         wchar_t* buf, DWORD bufChars) {
    DWORD type = 0, need = 0;
    buf[0] = 0;
    return SetupDiGetDeviceRegistryPropertyW(set, dev, prop, &type,
               (PBYTE)buf, bufChars * sizeof(wchar_t), &need) != FALSE;
}
// Finds radio device; caller SetupDiDestroyDeviceInfoList(*setOut).
static bool BtFindRadioDevice(HDEVINFO* setOut, SP_DEVINFO_DATA* devOut,
                              bool* disabledOut, bool verbose = false) {
    *setOut = INVALID_HANDLE_VALUE;
    g_btCandidates.clear(); g_btCandidateCount = 0;
    for (int pass = 0; pass < 2; pass++) {
        DWORD flags = pass == 0 ? DIGCF_PRESENT : 0;
        HDEVINFO set = SetupDiGetClassDevsW(&GUID_DEVCLASS_BT_LOCAL, nullptr,
                                            nullptr, flags);
        if (set == INVALID_HANDLE_VALUE) {
            Log("SetupDiGetClassDevs Bluetooth pass=%d err=%lu", pass, GetLastError());
            continue;
        }
        SP_DEVINFO_DATA fallback{}; bool haveFallback = false;
        for (DWORD i = 0;; i++) {
            SP_DEVINFO_DATA dev{}; dev.cbSize = sizeof(dev);
            if (!SetupDiEnumDeviceInfo(set, i, &dev)) break;
            wchar_t desc[256], hwids[512];
            BtDeviceProp(set, &dev, SPDRP_DEVICEDESC, desc, 256);
            BtDeviceProp(set, &dev, SPDRP_HARDWAREID, hwids, 512);
            ULONG status = 0, problem = 0;
            CONFIGRET cr = CM_Get_DevNode_Status(&status, &problem, dev.DevInst, 0);
            {
                char line[640];
                snprintf(line, sizeof(line),
                    "bt candidate pass=%d desc='%s' hwid='%s' status=0x%lx problem=%lu cr=%lu",
                    pass, ToUtf8(desc).c_str(), ToUtf8(hwids).c_str(),
                    status, problem, (unsigned long)cr);
                g_btCandidateCount++;
                (void)line; // v0.3.6: candidates never dumped, count only
            }
            bool isUsb = wcsncmp(hwids, L"USB\\", 4) == 0;
            if (isUsb) {
                if (verbose)
                    Log("bt chosen device desc='%s' hwid='%s' candidates=%d",
                        ToUtf8(desc).c_str(), ToUtf8(hwids).c_str(),
                        g_btCandidateCount);
                *setOut = set; *devOut = dev;
                *disabledOut = (problem == CM_PROB_DISABLED);
                return true;
            }
            if (!haveFallback && wcsstr(desc, L"Adapter")) {
                fallback = dev; haveFallback = true;
                *disabledOut = (problem == CM_PROB_DISABLED);
            }
        }
        if (haveFallback) { *setOut = set; *devOut = fallback; return true; }
        SetupDiDestroyDeviceInfoList(set);
    }
    Log("bt radio device not found via SetupAPI");
    return false;
}
// Parent USB composite device (VID_0489&PID_E0D9 without &MI_00):
// disabling the MI_00 Bluetooth function was rejected with
// 0xE0000231 on the device, the parent may accept DIF_PROPERTYCHANGE.
static std::wstring BtInstanceId(DEVINST inst) {
    wchar_t buf[512] = {};
    if (CM_Get_Device_IDW(inst, buf, 512, 0) != CR_SUCCESS) return L"";
    return buf;
}
static bool BtParentId(DEVINST inst, std::wstring* parentId) {
    DEVINST parent = 0;
    CONFIGRET cr = CM_Get_Parent(&parent, inst, 0);
    if (cr != CR_SUCCESS) {
        Log("CM_Get_Parent cr=%lu", (unsigned long)cr);
        return false;
    }
    *parentId = BtInstanceId(parent);
    ULONG status = 0, problem = 0;
    CM_Get_DevNode_Status(&status, &problem, parent, 0);
    Log("bt parent chain: parent='%s' status=0x%lx problem=%lu",
        ToUtf8(parentId->c_str()).c_str(), status, problem);
    DEVINST grand = 0;
    if (CM_Get_Parent(&grand, parent, 0) == CR_SUCCESS)
        Log("bt parent chain: grandparent='%s'",
            ToUtf8(BtInstanceId(grand).c_str()).c_str());
    return !parentId->empty();
}
static bool BtSetStateByInstanceId(const std::wstring& id, bool on,
                                   const char* label) {
    HDEVINFO set = SetupDiCreateDeviceInfoList(nullptr, nullptr);
    if (set == INVALID_HANDLE_VALUE) {
        Log("%s SetupDiCreateDeviceInfoList err=%lu", label, GetLastError());
        return false;
    }
    SP_DEVINFO_DATA dev{}; dev.cbSize = sizeof(dev);
    BOOL ok = SetupDiOpenDeviceInfoW(set, id.c_str(), nullptr, 0, &dev);
    DWORD err = ok ? ERROR_SUCCESS : GetLastError();
    if (ok) {
        SP_PROPCHANGE_PARAMS params{};
        params.ClassInstallHeader.cbSize = sizeof(SP_CLASSINSTALL_HEADER);
        params.ClassInstallHeader.InstallFunction = DIF_PROPERTYCHANGE;
        params.StateChange = on ? DICS_ENABLE : DICS_DISABLE;
        params.Scope = DICS_FLAG_GLOBAL;
        params.HwProfile = 0;
        ok = SetupDiSetClassInstallParamsW(set, &dev,
                 &params.ClassInstallHeader, sizeof(params));
        err = ok ? ERROR_SUCCESS : GetLastError();
        if (ok) {
            ok = SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, set, &dev);
            err = ok ? ERROR_SUCCESS : GetLastError();
        }
    }
    Log("%s DIF_PROPERTYCHANGE %s id='%s' ok=%d err=%lu (0x%08lX)",
        label, on ? "ENABLE" : "DISABLE", ToUtf8(id.c_str()).c_str(),
        ok ? 1 : 0, err, err);
    SetupDiDestroyDeviceInfoList(set);
    return ok != FALSE;
}
// CM_Disable_DevNode / CM_Enable_DevNode path (v0.3.6): DIF_PROPERTYCHANGE
// was rejected with 0xE0000231 for both MI_00 and the parent composite.
static bool BtCmSetStateByInstanceId(const std::wstring& id, bool on,
                                     const char* label) {
    DEVINST inst = 0;
    CONFIGRET cr = CM_Locate_DevNodeW(&inst, (DEVINSTID_W)id.c_str(),
                                      CM_LOCATE_DEVNODE_NORMAL);
    if (cr != CR_SUCCESS) {
        Log("%s CM_Locate_DevNode '%s' cr=%lu", label,
            ToUtf8(id.c_str()).c_str(), (unsigned long)cr);
        return false;
    }
    cr = on ? CM_Enable_DevNode(inst, 0) : CM_Disable_DevNode(inst, 0);
    Log("%s %s id='%s' CONFIGRET=%lu", label,
        on ? "CM_Enable_DevNode" : "CM_Disable_DevNode",
        ToUtf8(id.c_str()).c_str(), (unsigned long)cr);
    return cr == CR_SUCCESS;
}
static bool BtReadStateByInstanceId(const std::wstring& id, bool* on) {
    DEVINST inst = 0;
    CONFIGRET cr = CM_Locate_DevNodeW(&inst, (DEVINSTID_W)id.c_str(),
                                      CM_LOCATE_DEVNODE_NORMAL);
    if (cr != CR_SUCCESS) {
        Log("CM_Locate_DevNode '%s' cr=%lu", ToUtf8(id.c_str()).c_str(),
            (unsigned long)cr);
        return false;
    }
    ULONG status = 0, problem = 0;
    cr = CM_Get_DevNode_Status(&status, &problem, inst, 0);
    if (cr != CR_SUCCESS) return false;
    *on = (problem != CM_PROB_DISABLED);
    Log("ReadBluetooth via parent device disabled=%d on=%d problem=%lu",
        *on ? 0 : 1, *on ? 1 : 0, problem);
    return true;
}

// Bluetooth toggle via WinRT Windows.Devices.Radios (the same API
// the Windows quick-settings panel uses). SetupAPI device disable
// was rejected on this machine (err 0xE0000231), so it is only a
// fallback now. Interfaces hand-declared (GUIDs verified against
// the mingw windows.devices.radios.h); async ops are polled with a
// message pump because we run on the UI (STA) thread.
namespace radios {
struct IRadio;
enum RadioAccessStatus { AccessUnspecified = 0, AccessAllowed = 1,
                         AccessDeniedByUser = 2, AccessDeniedBySystem = 3 };
enum RadioKind { KindOther = 0, KindWiFi = 1, KindMobile = 2,
                 KindBluetooth = 3, KindFM = 4 };
enum RadioState { StateUnknown = 0, StateOn = 1, StateOff = 2,
                  StateDisabled = 3 };
enum AsyncStatus { AsyncStarted = 0, AsyncCompleted = 1,
                   AsyncCanceled = 2, AsyncError = 3 };

struct IAsyncInfo : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Id(UINT32* id) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Status(AsyncStatus* status) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ErrorCode(HRESULT* errorCode) = 0;
    virtual HRESULT STDMETHODCALLTYPE Cancel() = 0;
    virtual HRESULT STDMETHODCALLTYPE Close() = 0;
};
template <typename T>
struct IAsyncOperation : IAsyncInfo {
    virtual HRESULT STDMETHODCALLTYPE put_Completed(void* handler) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Completed(void** handler) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetResults(T* results) = 0;
};
template <typename T>
struct IVectorView : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE GetAt(UINT32 index, T* item) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Size(UINT32* size) = 0;
    virtual HRESULT STDMETHODCALLTYPE IndexOf(T value, UINT32* index,
                                              boolean* found) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetMany(UINT32 startIndex,
                                              UINT32 capacity, T* items,
                                              UINT32* actual) = 0;
};
struct IRadio : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE SetStateAsync(
        RadioState value, IAsyncOperation<RadioAccessStatus>** retval) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_StateChanged(void* handler,
                                                       INT64* cookie) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_StateChanged(INT64 cookie) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_State(RadioState* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Name(HSTRING* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Kind(RadioKind* value) = 0;
};
struct IRadioStatics : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE GetRadiosAsync(
        IAsyncOperation<IVectorView<IRadio*>*>** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceSelector(HSTRING* selector) = 0;
    virtual HRESULT STDMETHODCALLTYPE FromIdAsync(
        HSTRING id, IAsyncOperation<IRadio*>** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE RequestAccessAsync(
        IAsyncOperation<RadioAccessStatus>** value) = 0;
};
static const GUID IID_IRadioStatics_Local =
    {0x5fb6a12e,0x67cb,0x46ae,{0xaa,0xe9,0x65,0x91,0x9f,0x86,0xef,0xf4}};
} // namespace radios


// WinRT entry points live in combase.dll; zig/mingw ships no
// runtimeobject/combase import library, so load them dynamically.
typedef HRESULT (WINAPI* RoInitializeFn)(RO_INIT_TYPE);
typedef HRESULT (WINAPI* RoGetActivationFactoryFn)(HSTRING, REFIID, void**);
typedef HRESULT (WINAPI* WindowsCreateStringFn)(LPCWSTR, UINT32, HSTRING*);
typedef HRESULT (WINAPI* WindowsDeleteStringFn)(HSTRING);
typedef PCWSTR (WINAPI* WindowsGetStringRawBufferFn)(HSTRING, UINT32*);
struct RoApi {
    HMODULE dll = nullptr;
    RoInitializeFn initialize = nullptr;
    RoGetActivationFactoryFn getFactory = nullptr;
    WindowsCreateStringFn createString = nullptr;
    WindowsDeleteStringFn deleteString = nullptr;
    WindowsGetStringRawBufferFn rawBuffer = nullptr;
    bool tried = false;
};
static RoApi g_ro;
static bool RoLoad() {
    if (g_ro.tried) return g_ro.dll && g_ro.initialize && g_ro.getFactory &&
                            g_ro.createString && g_ro.deleteString &&
                            g_ro.rawBuffer;
    g_ro.tried = true;
    g_ro.dll = LoadLibraryW(L"combase.dll");
    if (!g_ro.dll) { Log("LoadLibrary combase.dll err=%lu", GetLastError()); return false; }
    g_ro.initialize = (RoInitializeFn)GetProcAddress(g_ro.dll, "RoInitialize");
    g_ro.getFactory = (RoGetActivationFactoryFn)GetProcAddress(g_ro.dll, "RoGetActivationFactory");
    g_ro.createString = (WindowsCreateStringFn)GetProcAddress(g_ro.dll, "WindowsCreateString");
    g_ro.deleteString = (WindowsDeleteStringFn)GetProcAddress(g_ro.dll, "WindowsDeleteString");
    g_ro.rawBuffer = (WindowsGetStringRawBufferFn)GetProcAddress(g_ro.dll, "WindowsGetStringRawBuffer");
    Log("combase loaded: init=%d factory=%d create=%d delete=%d raw=%d",
        g_ro.initialize != nullptr, g_ro.getFactory != nullptr,
        g_ro.createString != nullptr, g_ro.deleteString != nullptr,
        g_ro.rawBuffer != nullptr);
    return RoLoad();
}

// WinRT runs on a dedicated MTA worker thread (v0.3.6):
// RequestAccessAsync never completed while polled on the UI STA
// thread (full 10 s timeout twice on the device).
static bool RoInitThreadMta() {
    if (!RoLoad() || !g_ro.initialize) return false;
    HRESULT hr = g_ro.initialize(RO_INIT_MULTITHREADED);
    Log("RoInitialize(MTA) thread=%lu hr=0x%08lX",
        GetCurrentThreadId(), (unsigned long)hr);
    return SUCCEEDED(hr) || hr == S_FALSE || hr == RPC_E_CHANGED_MODE;
}
// Poll an async op to completion (timeout ms), pumping messages so
// the STA thread does not deadlock against WinRT callbacks.
// On timeout we do NOT Cancel()/Close()/Release() the op: v0.3.2
// crashed in/after that path (log ended at "cancelling", no exit
// line). Instead the op is abandoned (reference deliberately leaked,
// *abandoned=true) and the caller must not touch it again.
template <typename T>
static bool WaitAsync(radios::IAsyncOperation<T>* op, T* result,
                      const char* what, DWORD timeoutMs = 10000,
                      bool* abandoned = nullptr) {
    if (abandoned) *abandoned = false;
    if (!op) { Log("%s: null async op", what); return false; }
    DWORD start = GetTickCount();
    for (;;) {
        radios::AsyncStatus st = radios::AsyncStarted;
        HRESULT hr = op->get_Status(&st);
        if (FAILED(hr)) {
            Log("%s get_Status hr=0x%08lX", what, (unsigned long)hr);
            return false;
        }
        if (st == radios::AsyncCompleted) {
            hr = op->GetResults(result);
            Log("%s completed GetResults hr=0x%08lX", what, (unsigned long)hr);
            return SUCCEEDED(hr);
        }
        if (st == radios::AsyncCanceled || st == radios::AsyncError) {
            HRESULT ec = E_FAIL;
            op->get_ErrorCode(&ec);
            Log("%s async status=%d errorCode=0x%08lX", what, (int)st,
                (unsigned long)ec);
            return false;
        }
        if (GetTickCount() - start > timeoutMs) {
            Log("%s async timeout after %lu ms, abandoning op (no cancel/release)",
                what, timeoutMs);
            if (abandoned) *abandoned = true;
            return false;
        }
        Sleep(20); // MTA worker thread: no message pump needed
    }
}
static radios::IRadioStatics* RadioStatics() {
    if (!RoLoad() || !g_ro.createString || !g_ro.getFactory ||
        !g_ro.deleteString) {
        Log("RadioStatics: WinRT entry points unavailable");
        return nullptr;
    }
    const wchar_t* cls = L"Windows.Devices.Radios.Radio";
    HSTRING hs = nullptr;
    HRESULT hr = g_ro.createString(cls, (UINT32)wcslen(cls), &hs);
    if (FAILED(hr)) {
        Log("WindowsCreateString Radio hr=0x%08lX", (unsigned long)hr);
        return nullptr;
    }
    radios::IRadioStatics* statics = nullptr;
    hr = g_ro.getFactory(hs, radios::IID_IRadioStatics_Local,
                         (void**)&statics);
    g_ro.deleteString(hs);
    Log("RoGetActivationFactory Radio hr=0x%08lX statics=%p",
        (unsigned long)hr, (void*)statics);
    // v0.3.6 vtable audit vs mingw windows.devices.radios.h:
    // IUnknown 0-2, IInspectable 3-5, IRadioStatics GetRadiosAsync=6
    // GetDeviceSelector=7 FromIdAsync=8 RequestAccessAsync=9;
    // IRadio SetStateAsync=6 add_StateChanged=7 remove=8 get_State=9
    // get_Name=10 get_Kind=11; IAsyncInfo get_Id=6 get_Status=7
    // get_ErrorCode=8 Cancel=9 Close=10; IAsyncOperation
    // put_Completed=11 get_Completed=12 GetResults=13; IVectorView
    // GetAt=6 get_Size=7 IndexOf=8 GetMany=9. Hand declarations
    // match this order exactly - slots are NOT the hang cause.
    Log("bt vtable audit: GetRadiosAsync slot6 RequestAccessAsync slot9 SetStateAsync slot6 get_Status slot7 GetResults slot13 (verified vs mingw headers)");
    return SUCCEEDED(hr) ? statics : nullptr;
}
// Find the Bluetooth radio; caller Release()s it. Logs every radio.
static radios::IRadio* FindBluetoothRadio(radios::IRadioStatics* statics) {
    if (!statics) { Log("FindBluetoothRadio: null statics"); return nullptr; }
    radios::IAsyncOperation<radios::IVectorView<radios::IRadio*>*>* op = nullptr;
    HRESULT hr = statics->GetRadiosAsync(&op);
    Log("GetRadiosAsync hr=0x%08lX", (unsigned long)hr);
    if (FAILED(hr) || !op) return nullptr;
    radios::IVectorView<radios::IRadio*>* view = nullptr;
    bool abandoned = false;
    bool ok = WaitAsync(op, &view, "GetRadiosAsync", 3000, &abandoned);
    if (!abandoned) op->Release(); // abandoned: leak ref, never touch again
    if (!ok || !view) return nullptr;
    UINT32 count = 0;
    view->get_Size(&count);
    Log("radios count=%u", count);
    radios::IRadio* found = nullptr;
    for (UINT32 i = 0; i < count; i++) {
        radios::IRadio* radio = nullptr;
        if (FAILED(view->GetAt(i, &radio)) || !radio) continue;
        radios::RadioKind kind = radios::KindOther;
        radios::RadioState state = radios::StateUnknown;
        radio->get_Kind(&kind);
        radio->get_State(&state);
        HSTRING name = nullptr;
        std::string nameUtf8;
        if (SUCCEEDED(radio->get_Name(&name)) && name) {
            UINT32 len = 0;
            const wchar_t* raw = g_ro.rawBuffer(name, &len);
            if (raw) nameUtf8 = ToUtf8(raw);
            g_ro.deleteString(name);
        }
        Log("radio[%u] kind=%d state=%d name='%s'", i, (int)kind,
            (int)state, nameUtf8.c_str());
        if (kind == radios::KindBluetooth && !found) found = radio;
        else radio->Release();
    }
    view->Release();
    if (!found) Log("bluetooth radio not found via WinRT");
    return found;
}
static bool WriteBluetoothWinRtInner(bool on) {
    Log("WriteBluetooth on=%d called (WinRT Radios, worker thread=%lu)",
        on ? 1 : 0, GetCurrentThreadId());
    if (!RoInitThreadMta()) return false;
    radios::IRadioStatics* statics = RadioStatics();
    if (!statics) return false;
    // v0.3.6: try GetRadiosAsync directly first - RequestAccessAsync
    // hung the full timeout on this device (UI STA and MTA worker).
    // Only if the direct path finds no radio, request access (5 s)
    // and retry once.
    radios::IRadio* radio = FindBluetoothRadio(statics);
    if (!radio) {
        Log("direct GetRadiosAsync found no bluetooth radio, trying RequestAccessAsync");
        // v0.3.9: consent prompt may need an owner window in an
        // unpackaged app; hand the factory our panel HWND first.
        {
            static const GUID IID_IInitializeWithWindow_Local =
                {0x3e68d4bd,0x7135,0x4d10,{0x80,0x18,0x9f,0xb6,0xd9,0xf3,0x3f,0xa1}};
            struct IInitWithWindow : IUnknown {
                virtual HRESULT STDMETHODCALLTYPE Initialize(HWND) = 0;
            };
            IInitWithWindow* iww = nullptr;
            HRESULT qihr = statics->QueryInterface(
                IID_IInitializeWithWindow_Local, (void**)&iww);
            HRESULT inithr = E_FAIL;
            if (SUCCEEDED(qihr) && iww) {
                inithr = iww->Initialize(g_hwnd);
                iww->Release();
            }
            Log("bt InitializeWithWindow qi hr=0x%08lX init hr=0x%08lX hwnd=%p",
                (unsigned long)qihr, (unsigned long)inithr, (void*)g_hwnd);
        }
        radios::IAsyncOperation<radios::RadioAccessStatus>* accessOp = nullptr;
        HRESULT hr = statics->RequestAccessAsync(&accessOp);
        Log("RequestAccessAsync hr=0x%08lX", (unsigned long)hr);
        radios::RadioAccessStatus access = radios::AccessUnspecified;
        bool accessAbandoned = false;
        bool accessOk = SUCCEEDED(hr) && accessOp &&
                        WaitAsync(accessOp, &access, "RequestAccessAsync", 3000,
                                  &accessAbandoned);
        if (accessOp && !accessAbandoned) accessOp->Release();
        Log("radio access ok=%d status=%d (1=Allowed 2=DeniedByUser 3=DeniedBySystem)",
            accessOk ? 1 : 0, (int)access);
        if (accessOk && access == radios::AccessAllowed)
            radio = FindBluetoothRadio(statics);
    }
    statics->Release();
    if (!radio) return false;
    radios::RadioState state = radios::StateUnknown;
    HRESULT hr;
    radio->get_State(&state);
    Log("bluetooth radio state before=%d want=%d", (int)state,
        on ? (int)radios::StateOn : (int)radios::StateOff);
    if ((state == radios::StateOn) == on && state != radios::StateUnknown &&
        state != radios::StateDisabled) {
        Log("WriteBluetooth already in desired state (WinRT)");
        radio->Release();
        return true;
    }
    radios::IAsyncOperation<radios::RadioAccessStatus>* setOp = nullptr;
    hr = radio->SetStateAsync(on ? radios::StateOn : radios::StateOff, &setOp);
    Log("SetStateAsync(%s) hr=0x%08lX", on ? "On" : "Off", (unsigned long)hr);
    radios::RadioAccessStatus result = radios::AccessUnspecified;
    bool setAbandoned = false;
    bool ok = SUCCEEDED(hr) && setOp &&
              WaitAsync(setOp, &result, "SetStateAsync", 3000, &setAbandoned);
    if (setOp && !setAbandoned) setOp->Release();
    radios::RadioState after = radios::StateUnknown;
    radio->get_State(&after);
    Log("SetStateAsync ok=%d accessResult=%d stateAfter=%d",
        ok ? 1 : 0, (int)result, (int)after);
    radio->Release();
    return ok && result == radios::AccessAllowed;
}

struct BtWorkerCtx { bool on; bool result; };
static volatile LONG g_btWorkerRunning = 0;
static DWORD WINAPI BtWorkerProc(LPVOID p) {
    auto* ctx = (BtWorkerCtx*)p;
    ctx->result = WriteBluetoothWinRtInner(ctx->on);
    Log("bt WinRT worker done result=%d thread=%lu",
        ctx->result ? 1 : 0, GetCurrentThreadId());
    InterlockedExchange(&g_btWorkerRunning, 0);
    return 0;
}
// Run the WinRT sequence on an MTA worker; UI thread waits pumping
// messages (panel stays responsive), 15 s overall, abandon on timeout.
static bool WriteBluetoothWinRt(bool on) {
    if (InterlockedCompareExchange(&g_btWorkerRunning, 1, 0) != 0) {
        Log("bt WinRT worker already running, skipping WinRT path");
        return false;
    }
    auto* ctx = new BtWorkerCtx{on, false};
    HANDLE th = CreateThread(nullptr, 0, BtWorkerProc, ctx, 0, nullptr);
    if (!th) {
        Log("CreateThread bt worker err=%lu", GetLastError());
        InterlockedExchange(&g_btWorkerRunning, 0);
        delete ctx;
        return false;
    }
    DWORD start = GetTickCount();
    bool done = false;
    while (GetTickCount() - start < 15000) {
        DWORD wait = MsgWaitForMultipleObjects(1, &th, FALSE, 100,
                                               QS_ALLINPUT);
        if (wait == WAIT_OBJECT_0) { done = true; break; }
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (!done) {
        Log("bt WinRT worker timeout 15s, abandoning thread (leaked ctx)");
        CloseHandle(th);
        return false; // ctx/thread leaked deliberately, flag cleared by worker
    }
    CloseHandle(th);
    bool r = ctx->result;
    delete ctx;
    Log("bt WinRT worker joined result=%d elapsed=%lu ms",
        r ? 1 : 0, GetTickCount() - start);
    return r;
}

// Bluetooth state for the checkbox: SetupAPI only. WinRT
// GetRadiosAsync blocked ~10 s on every startup/refresh on the
// device and its timeout path crashed v0.3.2, so WinRT is used
// ONLY on an explicit toggle click (WriteBluetooth), never here.
static bool ReadBluetooth(bool* on) {
    // v0.3.9: after an IOCTL toggle the PnP node stays enabled, so
    // SetupAPI disabled-flag no longer reflects the switch. Host
    // radio enumeration does: present = on, absent = off. Only
    // trust it when the radio interface device itself exists.
    {
        HANDLE iface = BtOpenRadioInterface();
        if (iface) {
            CloseHandle(iface);
            *on = BtRadioEnumerated();
            Log("ReadBluetooth via radio enumeration on=%d", *on ? 1 : 0);
            return true;
        }
    }
    // If the parent composite was the device that last succeeded,
    // its state is the truth (MI_00 vanishes when parent is off).
    if (g_btLastPath == 2 && !g_btParentId.empty() &&
        BtReadStateByInstanceId(g_btParentId, on))
        return true;
    HDEVINFO set; SP_DEVINFO_DATA dev{}; bool disabled = false;
    if (!BtFindRadioDevice(&set, &dev, &disabled)) {
        HANDLE radio = BtFirstRadio(true); // quiet: err 259 spam (v2.4.6)
        if (!radio) return false;
        BOOL conn = g_bt.isConnectable ? g_bt.isConnectable(radio) : FALSE;
        CloseHandle(radio);
        *on = conn != FALSE;
        Log("ReadBluetooth via bthprops on=%d", *on ? 1 : 0);
        return true;
    }
    SetupDiDestroyDeviceInfoList(set);
    *on = !disabled;
    Log("ReadBluetooth via SetupAPI disabled=%d on=%d candidates=%d",
        disabled ? 1 : 0, *on ? 1 : 0, g_btCandidateCount);
    return true;
}
// Order (v0.3.9): BTH IOCTL -> WinRT-direct (worker) -> CM_Disable parent ->
// CM_Disable MI_00 -> SetupAPI MI_00 -> SetupAPI parent.
// If the parent was disabled by us, enabling goes straight to it.
static bool WriteBluetooth(bool on) {
    if (on && g_btLastPath == 2 && !g_btParentId.empty()) {
        Log("WriteBluetooth enable via remembered parent device first");
        if (BtCmSetStateByInstanceId(g_btParentId, true, "bt-parent-cm") ||
            BtSetStateByInstanceId(g_btParentId, true, "bt-parent")) {
            Sleep(1500);
            bool actual = false;
            if (BtReadStateByInstanceId(g_btParentId, &actual) && actual)
                return true;
            Log("bt parent enable reported ok but state read=%d", actual ? 1 : 0);
            return true;
        }
    }
    if (WriteBluetoothIoctl(on)) { g_btLastPath = 0; return true; }
    Log("WriteBluetooth IOCTL failed, trying WinRT");
    if (WriteBluetoothWinRt(on)) { g_btLastPath = 0; return true; }
    Log("WriteBluetooth WinRT failed, falling back to device paths");
    HDEVINFO set; SP_DEVINFO_DATA dev{}; bool disabled = false;
    bool found = BtFindRadioDevice(&set, &dev, &disabled, true);
    std::wstring parentId, miId;
    DEVINST devInst = found ? dev.DevInst : 0;
    if (found) {
        miId = BtInstanceId(devInst);
        BtParentId(devInst, &parentId);
    }
    if (found && on == !disabled && g_btLastPath != 2) {
        Log("WriteBluetooth already in desired state");
        SetupDiDestroyDeviceInfoList(set);
        return true;
    }
    auto verifyParent = [&]() -> bool {
        Sleep(1500);
        bool actual = !on;
        bool readOk = BtReadStateByInstanceId(parentId, &actual);
        Log("bt parent toggle want=%d readOk=%d actual=%d",
            on ? 1 : 0, readOk ? 1 : 0, actual ? 1 : 0);
        return true;
    };
    if (!parentId.empty() &&
        BtCmSetStateByInstanceId(parentId, on, "bt-parent-cm")) {
        g_btLastPath = 2; g_btParentId = parentId;
        if (found) SetupDiDestroyDeviceInfoList(set);
        return verifyParent();
    }
    if (!miId.empty() && BtCmSetStateByInstanceId(miId, on, "bt-mi00-cm")) {
        g_btLastPath = 1;
        if (found) SetupDiDestroyDeviceInfoList(set);
        Sleep(1000);
        return true;
    }
    if (found) {
        SP_PROPCHANGE_PARAMS params{};
        params.ClassInstallHeader.cbSize = sizeof(SP_CLASSINSTALL_HEADER);
        params.ClassInstallHeader.InstallFunction = DIF_PROPERTYCHANGE;
        params.StateChange = on ? DICS_ENABLE : DICS_DISABLE;
        params.Scope = DICS_FLAG_GLOBAL;
        params.HwProfile = 0;
        BOOL ok = SetupDiSetClassInstallParamsW(set, &dev,
                      &params.ClassInstallHeader, sizeof(params));
        DWORD err = ok ? ERROR_SUCCESS : GetLastError();
        if (ok) {
            ok = SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, set, &dev);
            err = ok ? ERROR_SUCCESS : GetLastError();
        }
        Log("SetupDi DIF_PROPERTYCHANGE %s (MI_00) ok=%d err=%lu (0x%08lX)",
            on ? "ENABLE" : "DISABLE", ok ? 1 : 0, err, err);
        SetupDiDestroyDeviceInfoList(set);
        if (ok) { g_btLastPath = 1; return true; }
    }
    if (!parentId.empty() &&
        BtSetStateByInstanceId(parentId, on, "bt-parent")) {
        g_btLastPath = 2; g_btParentId = parentId;
        return verifyParent();
    }
    Log("WriteBluetooth all paths failed; candidates=%d", g_btCandidateCount);
    return false;
}


// v1.7.1 Bluetooth safety. Incident: radio-off via the driver
// IOCTL (payload 4) persisted across a reboot and the radio
// dropped out of PnP enumeration entirely — no quick-settings
// toggle, device only visible as hidden in Device Manager.
// The IOCTL talks to the driver below the Windows radio-state
// service, so Windows may treat the radio as absent instead of
// "off" after restart. Mitigations: profiles/saved settings
// never restore BT off, and startup auto-recovers a missing
// radio once.
// True if the Bluetooth radio device node is present (not just
// remembered/hidden) in PnP enumeration.
static bool BtDevicePresent() {
    HDEVINFO set = SetupDiGetClassDevsW(&GUID_DEVCLASS_BT_LOCAL, nullptr,
                                        nullptr, DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) return false;
    bool present = false;
    for (DWORD i = 0;; i++) {
        SP_DEVINFO_DATA dev{}; dev.cbSize = sizeof(dev);
        if (!SetupDiEnumDeviceInfo(set, i, &dev)) break;
        wchar_t desc[256], hwids[512];
        BtDeviceProp(set, &dev, SPDRP_DEVICEDESC, desc, 256);
        BtDeviceProp(set, &dev, SPDRP_HARDWAREID, hwids, 512);
        if (wcsncmp(hwids, L"USB\\", 4) == 0 || wcsstr(desc, L"Adapter")) {
            present = true; break;
        }
    }
    SetupDiDestroyDeviceInfoList(set);
    return present;
}
// Startup auto-recovery: if the host radio is not enumerated
// but a Bluetooth device node exists (present or hidden), try
// turning the radio on once. Safety first: a vanished device is
// worse than BT being on; the user can toggle it off after
// startup (that explicit off is respected for the session).
static bool BtStartupRecovery() {
    if (g_btExplicitOffSession) {
        Log("bt startup recovery skipped: explicit off this session");
        return false;
    }
    if (BtRadioEnumerated()) {
        Log("bt startup recovery: radio present, nothing to do");
        return false;
    }
    HDEVINFO set; SP_DEVINFO_DATA dev{}; bool disabled = false;
    bool known = BtFindRadioDevice(&set, &dev, &disabled);
    if (known) SetupDiDestroyDeviceInfoList(set);
    HANDLE iface = BtOpenRadioInterface();
    bool ifacePresent = iface != nullptr;
    if (iface) CloseHandle(iface);
    Log("bt startup recovery: radio not enumerated knownDevice=%d disabled=%d iface=%d present=%d",
        known ? 1 : 0, disabled ? 1 : 0, ifacePresent ? 1 : 0,
        BtDevicePresent() ? 1 : 0);
    if (!known && !ifacePresent) {
        Log("bt startup recovery skipped: no Bluetooth device known");
        return false;
    }
    bool ok = WriteBluetooth(true);
    // v2.4.6: the radio can take seconds to re-enumerate after
    // recovery; re-search instead of one instant check that left
    // the toggle showing the wrong state (Aul log err=259 series).
    bool enumerated = false;
    for (int i = 0; i < 10 && !enumerated; i++) {
        Sleep(500);
        enumerated = BtRadioEnumerated();
        if (enumerated)
            Log("bt startup recovery: radio enumerated after %d ms",
                (i + 1) * 500);
    }
    Log("bt startup recovery: radio-on attempt ok=%d enumerated=%d present=%d",
        ok ? 1 : 0, enumerated ? 1 : 0, BtDevicePresent() ? 1 : 0);
    return ok && enumerated;
}

// ---------- UI ----------
// Panel colors are variables since v1.1 (themes). Defaults = dark.
static COLORREF COL_BG     = RGB(24, 26, 32);
static COLORREF COL_TEXT   = RGB(232, 234, 240);
static COLORREF COL_MUTED  = RGB(155, 162, 178);
static COLORREF COL_ACCENT = RGB(72, 150, 255);
static COLORREF COL_BTN    = RGB(44, 48, 60);
static COLORREF COL_BTN_HI = RGB(58, 64, 80);
static COLORREF COL_BORDER = RGB(70, 76, 92);
static COLORREF COL_ONACCENT = RGB(255, 255, 255);
// Appearance: panel themes (v1.4: 10 colors, panel always
// opaque; transparency setting removed at user request).
static int g_theme = 0;
static COLORREF g_customColor = RGB(72, 150, 255); // accent, legacy key
// v2.8.0: palette colors per element, defaults = old dark theme.
static COLORREF g_customBg = RGB(24, 26, 32);
static COLORREF g_customBtn = RGB(44, 48, 60);
static COLORREF g_customText = RGB(232, 234, 240);
static bool g_startupVibration = true; // v2.8.0 point 3
static bool g_suppressVibApply = false;
static const int THEME_COUNT = 10;
static COLORREF MixCol(COLORREF a, COLORREF b, double t) {
    return RGB((int)(GetRValue(a) + (GetRValue(b) - GetRValue(a)) * t),
               (int)(GetGValue(a) + (GetGValue(b) - GetGValue(a)) * t),
               (int)(GetBValue(a) + (GetBValue(b) - GetBValue(a)) * t));
}
static void ApplyThemeColors(int theme) {
    g_theme = theme;
    if (theme == 10) { // v2.8.0: per-element palette colors
        COL_ACCENT = g_customColor;
        COL_BG = g_customBg;
        COL_BTN = g_customBtn;
        COL_BTN_HI = MixCol(COL_BTN, COL_ACCENT, 0.22);
        COL_BORDER = MixCol(COL_BTN, COL_ACCENT, 0.45);
        COL_TEXT = g_customText;
        COL_MUTED = MixCol(COL_BG, COL_TEXT, 0.62);
        double lum = 0.299*GetRValue(g_customColor) +
                     0.587*GetGValue(g_customColor) +
                     0.114*GetBValue(g_customColor);
        COL_ONACCENT = lum > 150 ? RGB(18,20,24) : RGB(255,255,255);
        return;
    }
    switch (theme) {
        case 1: // light
            COL_BG = RGB(238, 240, 244); COL_TEXT = RGB(28, 30, 38);
            COL_MUTED = RGB(96, 104, 120); COL_ACCENT = RGB(0, 110, 220);
            COL_BTN = RGB(220, 224, 232); COL_BTN_HI = RGB(204, 210, 222);
            COL_BORDER = RGB(170, 178, 194); COL_ONACCENT = RGB(255,255,255);
            break;
        case 2: // blue
            COL_BG = RGB(14, 28, 52); COL_TEXT = RGB(228, 238, 255);
            COL_MUTED = RGB(150, 175, 215); COL_ACCENT = RGB(40, 160, 255);
            COL_BTN = RGB(24, 48, 84); COL_BTN_HI = RGB(34, 66, 112);
            COL_BORDER = RGB(52, 92, 140); COL_ONACCENT = RGB(255,255,255);
            break;
        case 3: // violet
            COL_BG = RGB(34, 22, 52); COL_TEXT = RGB(242, 234, 255);
            COL_MUTED = RGB(185, 165, 220); COL_ACCENT = RGB(155, 90, 255);
            COL_BTN = RGB(56, 40, 84); COL_BTN_HI = RGB(74, 54, 110);
            COL_BORDER = RGB(96, 74, 140); COL_ONACCENT = RGB(255,255,255);
            break;
        case 4: // green
            COL_BG = RGB(16, 36, 26); COL_TEXT = RGB(230, 248, 236);
            COL_MUTED = RGB(155, 200, 170); COL_ACCENT = RGB(46, 204, 113);
            COL_BTN = RGB(26, 56, 40); COL_BTN_HI = RGB(36, 76, 54);
            COL_BORDER = RGB(52, 104, 74); COL_ONACCENT = RGB(255,255,255);
            break;
        case 5: // red
            COL_BG = RGB(44, 18, 20); COL_TEXT = RGB(252, 236, 236);
            COL_MUTED = RGB(215, 165, 165); COL_ACCENT = RGB(235, 64, 64);
            COL_BTN = RGB(70, 30, 34); COL_BTN_HI = RGB(94, 42, 46);
            COL_BORDER = RGB(128, 62, 66); COL_ONACCENT = RGB(255,255,255);
            break;
        case 6: // orange
            COL_BG = RGB(46, 30, 14); COL_TEXT = RGB(253, 242, 228);
            COL_MUTED = RGB(222, 190, 150); COL_ACCENT = RGB(245, 140, 32);
            COL_BTN = RGB(74, 50, 26); COL_BTN_HI = RGB(100, 68, 36);
            COL_BORDER = RGB(136, 96, 54); COL_ONACCENT = RGB(255,255,255);
            break;
        case 7: // pink
            COL_BG = RGB(48, 22, 38); COL_TEXT = RGB(253, 238, 246);
            COL_MUTED = RGB(224, 175, 200); COL_ACCENT = RGB(240, 90, 170);
            COL_BTN = RGB(76, 38, 60); COL_BTN_HI = RGB(102, 52, 82);
            COL_BORDER = RGB(140, 76, 112); COL_ONACCENT = RGB(255,255,255);
            break;
        case 8: // teal
            COL_BG = RGB(12, 38, 42); COL_TEXT = RGB(230, 250, 250);
            COL_MUTED = RGB(150, 205, 205); COL_ACCENT = RGB(32, 200, 190);
            COL_BTN = RGB(22, 60, 66); COL_BTN_HI = RGB(32, 82, 90);
            COL_BORDER = RGB(50, 112, 120); COL_ONACCENT = RGB(255,255,255);
            break;
        case 9: // graphite
            COL_BG = RGB(38, 38, 40); COL_TEXT = RGB(240, 240, 242);
            COL_MUTED = RGB(170, 170, 176); COL_ACCENT = RGB(160, 168, 184);
            COL_BTN = RGB(58, 58, 62); COL_BTN_HI = RGB(76, 76, 82);
            COL_BORDER = RGB(100, 100, 108); COL_ONACCENT = RGB(20,20,24);
            break;
        default: // dark
            g_theme = 0;
            COL_BG = RGB(24, 26, 32); COL_TEXT = RGB(232, 234, 240);
            COL_MUTED = RGB(155, 162, 178); COL_ACCENT = RGB(72, 150, 255);
            COL_BTN = RGB(44, 48, 60); COL_BTN_HI = RGB(58, 64, 80);
            COL_BORDER = RGB(70, 76, 92); COL_ONACCENT = RGB(255,255,255);
            break;
    }
}

enum {
    IDC_CLOSE = 100, IDC_MODE_QUIET, IDC_MODE_BALANCED, IDC_MODE_PERF, IDC_MODE_CUSTOM,
    IDC_SPL, IDC_SPPT, IDC_FPPT, IDC_APPLY_LIMITS,
    IDC_EPP, IDC_APPLY_EPP, IDC_BOOST, IDC_AUTOSTART,
    IDC_FAN_APPLY, IDC_FAN_RESET, IDC_FAN_QUIET, IDC_FAN_GAMING, IDC_FAN_FACTORY, IDC_FAN_MAX, // v2.2.4 gaming preset
    IDC_FAN_COOLING,
    IDC_HZ60, IDC_HZ144, IDC_BRIGHT, IDC_VOL, IDC_MUTE, IDC_WIFI, IDC_BT,
    IDC_FAN_SLIDER0 = 200, // .. +9
    IDC_RES0 = 220, // .. +3
    IDC_GP_VIB0 = 230, // .. +3 vibration level
    // 240..244 were vibration mode buttons, removed (v2.9.0):
    // modes felt identical in preview, level only remains.
    IDC_GP_LIGHT = 250, IDC_GP_BRIGHT,
    IDC_GP_COLOR0 = 260, // .. +5
    IDC_GP_LMODE0 = 270, // .. +3 light mode
    IDC_GP_TOUCH = 280,
    IDC_GP_TPVIB0 = 290, // .. +3 touchpad vibration
    IDC_FPS0 = 300, // .. +7 FPS limit buttons
    IDC_SYS0 = 320, // .. +10 system quick actions
    IDC_SYS_MIC = 335,
    IDC_PROF_APPLY0 = 340, // .. +3 profile apply
    IDC_PROF_SAVE0 = 350,  // .. +3 profile save
    IDC_PROF_RESTORE = 360, IDC_PROF_BACKUP,
    IDC_PROF_DELETE0 = 370, // .. +3 profile delete
    IDC_GP_REMAP_PREV0 = 400, // .. +4 remap cycle prev (Y1,Y2,Y3,M2,M3)
    IDC_GP_REMAP_NEXT0 = 410, // .. +4 remap cycle next
    IDC_GP_REMAP_RESET = 420,
    IDC_GP_DZL = 440, IDC_GP_DZR,
    IDC_LEGION_PREV0 = 450, // .. +1 Legion L/R action cycle prev
    IDC_LEGION_NEXT0 = 460, // .. +1 Legion L/R action cycle next
    IDC_LEGION_LONG_PREV0 = 465, // .. +1 long-press prev (v1.9.1)
    IDC_LEGION_LONG_NEXT0 = 470, // .. +1 long-press next (v1.9.1)
    IDC_OV_ENABLE = 480,
    IDC_OV_LAYOUT0 = 481, // .. +2 top/left/hidden
    IDC_OV_PRESET0 = 484, // .. +3 presets
    IDC_OV_BLOCK0 = 490,  // .. +13 block checkboxes
    IDC_OV_FONT = 510,    // overlay font size slider
    IDC_OV_PALETTE0 = 520, // .. +4 overlay palettes
    IDC_APP_WIDTH = 530,
    IDC_APP_THEME0 = 540,  // .. +9 panel themes (10 colors)
    IDC_CHARGE_LIMIT = 550,
    IDC_OV_ALERTS = 560, // overlay alert highlighting checkbox
    IDC_OV_BATTIME = 561, // overlay battery time checkbox (v1.9.6)
    IDC_OV_FSRC0 = 565, // .. +2 frame source own/RTSS/auto (v2.5.1)
    IDC_LANG_RU = 570, IDC_LANG_EN,
    IDC_SAVE_SETTINGS = 590, // save all settings (v1.6)
    IDC_SECTION0 = 600, // .. +12 section arrow buttons (v1.8)
    IDC_SECTION_HDR0 = 620, // .. +12 section header titles (v1.8)
    IDC_MACRO_PREV = 640, IDC_MACRO_NEXT, IDC_MACRO_RECORD,
    IDC_MACRO_CLEAR, IDC_MACRO_TEST,
    IDC_MACRO_PRESET0 = 645, // .. +4 quick combos (v1.9.2)
    IDC_AUTO_ENABLE = 650, IDC_AUTO_PREV, IDC_AUTO_NEXT,
    IDC_AUTO_BIND, IDC_AUTO_UNBIND, // v1.9.3 auto profile
    IDC_PROF_NAME_EDIT = 655, IDC_PROF_RENAME, // v1.9.4 rename
    IDC_GP_CAL0 = 660, // .. +3 calibration targets (v1.9.8; gyro targets removed in v2.8.0)
    IDC_GP_CAL_CANCEL = 666,
    IDC_CPU_THREADS = 670, IDC_APPLY_THREADS, IDC_THREADS_RESET, // v2.0.0
    IDC_WARM_ENABLE = 680, IDC_WARM_SLIDER, // v2.0.1 warm filter
    IDC_EXPORT_SETTINGS = 690, IDC_IMPORT_SETTINGS,
    IDC_UPDATE_CHECK, IDC_UPDATE_AUTO, IDC_UPDATE_OPEN, // v2.1.0
    IDC_SESS_ENABLE = 720, IDC_SESS_PREV, IDC_SESS_NEXT, IDC_SESS_FOLDER, IDC_SESS_DELETE, // v2.3.0 sessions
    IDC_SESS_MARK = 740, IDC_SESS_EXCLUDE, IDC_SESS_GAME_PREV, IDC_SESS_GAME_NEXT, IDC_SESS_GAME_REMOVE,
    IDC_SESS_EXCL_PREV, IDC_SESS_EXCL_NEXT, IDC_SESS_EXCL_REMOVE, // v2.4.4 manual lists
    IDC_MACRO_WIN_NEXT = 730, IDC_MACRO_WIN_PREV, // v2.3.1 window cycle presets
    IDC_AUTOSETUP = 750, // v2.4.6 auto-configure LunaControl
    IDC_TILE0 = 760, // .. +11 tiles (v2.4.8)
    IDC_TILE_ADD = 780, IDC_TILE_EDIT, IDC_TILE_PREV, IDC_TILE_NEXT,
    IDC_TILE_REMOVE, // v2.4.8 tile editor
    IDC_FEEDBACK_TG = 790, IDC_FEEDBACK_GH, // v2.5.0 feedback links
    IDC_RTSS_INSTALL = 792, // v2.5.7 install/start RTSS (FPS limit section)
    IDC_SC_ENABLE = 800, IDC_SC_SENSX, IDC_SC_SENSY, IDC_SC_DZ,
    IDC_SC_STICK_PREV, IDC_SC_STICK_NEXT,
    IDC_SC_ACT_PREV, IDC_SC_ACT_NEXT,
    IDC_SC_MODE_PREV, IDC_SC_MODE_NEXT,
    IDC_SC_ACTDELAY, // v2.6.3 stick cursor
    IDC_SC_CLICKS_PREV, IDC_SC_CLICKS_NEXT, // v2.6.4 LT/RT clicks
    IDC_OV_STYLE0 = 820, // .. +1 overlay style classic/Steam Deck (v2.6.5)
    IDC_UPDATE_DOWNLOAD = 822, // v2.6.9 download + install update
    IDC_SELFCHECK = 823, // v2.7.2 run self-check again
    IDC_RESTART_ADMIN = 824, // v2.7.6 restart elevated
    IDC_STARTUP_VIB = 825, IDC_PALETTE = 826, IDC_PALETTE_RESET = 827,
    IDC_PROF_ADD = 828, IDC_PROF_REMOVE = 829, // v2.8.0
    IDC_RSR_ENABLE = 830, IDC_RSR_SHARP, IDC_RIS_ENABLE, IDC_RIS_SHARP, // v2.9.0 RSR/RIS
    IDC_OV_BG = 834, IDC_OV_BG_TRANSP, IDC_OV_OUTLINE, // v2.9.0 overlay plate/outline
    IDC_MACRO_REPEAT = 837, IDC_MACRO_REPEAT_MS, // v2.9.0 macro hold-repeat
    IDC_UPDATE_WHATSNEW = 839, IDC_WHATSNEW_CLOSE = 840, // v2.9.0 what's new
    IDC_MACRO_MODE0 = 841, // .. +2 macro mode normal/repeat/hold
    IDC_START_SCREEN0 = 844, // .. +1 start screen tiles/sections (test)
    IDC_PANEL_TRANSP = 846, // panel transparency slider (test)
    IDC_HEADER_STYLE0 = 847, // .. +1 header cards/plain (test)
    IDC_GP_SLEEP0 = 849 // .. +5 controller sleep minutes (test)
};
static const UINT WM_APP_SHOW = WM_APP + 1;
static const UINT WM_APP_LEGION = WM_APP + 10;
static const UINT WM_APP_MACRO_REC_STOP = WM_APP + 11;
static const UINT WM_APP_CAL_STATUS = WM_APP + 12; // v1.9.8 wp: dev type, lp: status
static const UINT WM_APP_UPDATE = WM_APP + 13; // v2.1.0 update check result
static const UINT WM_APP_TRAY = WM_APP + 14; // v2.1.0 tray icon
static const UINT WM_APP_MACRO_TRIGGER = WM_APP + 15; // v2.2.0 wp: extra btn 0..4
static const UINT WM_APP_WINDOW_CYCLE = WM_APP + 16; // v2.3.1 wp: dir +1/-1 as int
static const UINT WM_APP_UPDATE_PROGRESS = WM_APP + 17; // v2.6.9 wp: percent
static const UINT WM_APP_UPDATE_DOWNLOAD = WM_APP + 18; // v2.6.9 wp: 0 ready, 1 failed
static const UINT WM_APP_SELFCHECK = WM_APP + 19; // v2.7.2 wp: 1 = re-dock panel
static const UINT WM_APP_SLEEP_REAPPLY = WM_APP + 21; // wp: 1 = HID reopen, 2 = reports resumed after idle (wake)

static HWND g_hContent = nullptr;      // viewport: clipped middle area
static HWND g_hCanvas = nullptr;       // full-height canvas inside viewport
static HWND g_hHint = nullptr;
static bool g_navConnectedFwd(); // defined with nav below
static bool NavXInputConnected(); // defined with nav below (v1.8.5)
static HWND g_navFocus = nullptr; // gamepad nav focus (v1.3)
static int g_scrollPos = 0, g_contentH = 0, g_viewTop = 0, g_viewH = 0;
static HWND g_hModeLabel, g_hStats1, g_hStats2, g_hStatus;
// Test (kossmonavt feedback): header info cards, owner-drawn
// statics "label\nvalue": CPU/GPU, PWR, VR / mode, fan, battery.
static HWND g_hHeaderCard[6] = {};
static HWND g_hModeBtn[4];
static HWND g_hSpl, g_hSppt, g_hFppt, g_hSplVal, g_hSpptVal, g_hFpptVal;
static HWND g_hEpp, g_hEppVal, g_hBoost, g_hAutostart;
static HWND g_hStartupVib = nullptr; // v2.8.0
static HWND g_hThreads, g_hThreadsVal; // v2.0.0 CPU thread limit
static HWND g_hFanSlider[10], g_hFanVal[10], g_hFanTemp[10];
static HWND g_hFanCooling;
static HWND g_hResBtn[4], g_hHzBtn[2];
static HWND g_hBright, g_hBrightVal, g_hVol, g_hVolVal, g_hMute, g_hWifi, g_hBt;
static HWND g_hWarmEnable, g_hWarmSlider, g_hWarmVal; // v2.0.1
static HWND g_hRsrEnable = nullptr, g_hRsrSharp = nullptr, g_hRsrVal = nullptr, g_hRsrHint = nullptr; // v2.9.0
static HWND g_hRisEnable = nullptr, g_hRisSharp = nullptr, g_hRisVal = nullptr, g_hRisHint = nullptr; // v2.9.0
static HWND g_hUpdateAuto = nullptr; // v2.1.0
static HWND g_hUpdateCheck = nullptr, g_hUpdateOpen = nullptr,
            g_hUpdateDownload = nullptr, g_hUpdateWhatsNew = nullptr; // v2.6.9 + v2.9.0 what's new
static void WhatsNewMaybeShowAfterUpdate(const char* why); // v2.9.0
static bool WhatsNewWindowVisible(); // v2.9.0
static void WhatsNewNavScroll(int lines); // v2.9.0
static void WhatsNewCloseWindow(const char* why); // v2.9.0
static void WhatsNewRefreshLanguage(); // v2.9.0
static void ForcePanelForeground(const char* why); // defined with nav
static void OvReassertTopmost(const char* why); // test: fullscreen overlay
static void SyncPanelPlate(const char* why, int panelVisible = -1);
static void ApplyPanelTransparency(const char* why); // layered state, below
static HWND g_hGpInfo, g_hGpVib[4], g_hGpLight, g_hGpBright, g_hGpBrightVal;
static HWND g_hGpColor[6], g_hGpLMode[4], g_hGpTouch, g_hGpTpVib[4];
static HWND g_hGpSleep[6]; // test: controller sleep timer
static HWND g_hGpRemapVal[5], g_hGpDzL, g_hGpDzR, g_hGpDzLVal, g_hGpDzRVal;
static HWND g_hLegionVal[2];
static HWND g_hLegionLongVal[2]; // v1.9.1 long-press action labels
static HWND g_hScEnable, g_hScSensX, g_hScSensY, g_hScDz, g_hScActDelay;
static HWND g_hScSensXVal, g_hScSensYVal, g_hScDzVal, g_hScActDelayVal;
static HWND g_hScStickVal, g_hScActVal, g_hScModeVal; // v2.6.3 stick cursor
static HWND g_hScClicksVal, g_hScClicksWarn; // v2.6.4 LT/RT clicks
// v1.9.8 calibration state (one at a time; see CAL_TARGETS below).
static HWND g_hCalBtn[4] = {};
static HWND g_hGpTestInfo = nullptr; // v2.0.0 gamepad test readout
static volatile LONG g_legionBtnAtomic = 0; // bit0 L, bit1 R (listener)
static volatile LONG g_legionHidOpen = 0; // v2.7.2 self-check
static volatile LONG g_legionReports = 0; // v2.7.2 self-check
static volatile LONG g_legionLastReportTick = 0; // listener: last report tick
// Saved controller sleep (ini sleep_min), mirrored for the
// listener/self-check threads: -1 = not set, 0 = never sleep.
// The firmware does not keep "never" across a long idle /
// reconnect (2027-01-01 log: written ok 18:58, pads asleep
// 22:16, reports back after a button press 22:17), so the
// saved value is re-applied at startup, on wake/reconnect,
// in the self-check and periodically while reports flow.
static volatile LONG g_gpSleepMinAtomic = -1;
static volatile LONG g_gpSleepLastOkTick = 0; // 0 = not applied this run
static volatile LONG g_gpSleepReapplyPending = 0; // listener -> UI post dedup
static HWND g_hCalInfo = nullptr, g_hCalCancel = nullptr;
enum { CAL_IDLE = 0, CAL_RUNNING, CAL_AWAITING, CAL_DONE };
static int g_calPhase = CAL_IDLE;
static int g_calActive = -1;  // running target index
static int g_calLast = -1;    // last started target index
// result: 0 none, 1 success, 2 failure, 3 no reply, 4 cancelled,
// 5 detached, 6 not found / start write failed,
// 7 stop write failed, 8 timeout + no reply
static int g_calResult = 0;
static int g_calStatusCode = -1;
static int g_calReason = 0; // v2.0.0 decoded failure reason
static int g_calGotStatus = -1; // verdict received while running
static DWORD g_calStartTick = 0, g_calAwaitDeadline = 0;
static int g_calTimeoutSec = 30, g_calLastShownSec = -1;
static const char* g_calStopReason = "";
static HWND g_hMacroName, g_hMacroSteps, g_hMacroRecord; // v1.9.2
static HWND g_hMacroMode[3] = {}; // test: normal/repeat/hold
static HWND g_hMacroRepeatMs = nullptr,
            g_hMacroRepeatVal = nullptr; // v2.9.0 hold-repeat
static HWND g_hFpsInfo, g_hFpsBtn[8];
static HWND g_hRtssInfo = nullptr, g_hRtssBtn = nullptr; // v2.5.7
static void RefreshRtssSection(); // defined with RTSS install below
static HWND g_hSysBatt, g_hSysMic, g_hChargeLimit;
static HWND g_hOvFont, g_hOvFontVal, g_hOvPalette[5], g_hOvAlerts, g_hOvBatTime;
static HWND g_hOvBg, g_hOvBgTransp, g_hOvBgVal, g_hOvOutline; // v2.9.0 plate/outline
static HWND g_hOvStyle[2] = {}; // v2.6.5 classic / Steam Deck
static HWND g_hAppWidth, g_hAppWidthVal;
static HWND g_hStartScreenBtn[2] = {}; // test: tiles / sections
static HWND g_hHeaderStyleBtn[2] = {}; // test: cards / plain
static HWND g_hPanelTransp = nullptr, g_hPanelTranspVal = nullptr;
static HWND g_hAppTheme[10];
static HWND g_hLangBtn[2] = {};
static HWND g_hProfInfo[8]; // v2.8.0 PROFILE_COUNT
static HWND g_hProfAdd = nullptr, g_hProfRemove = nullptr; // v2.8.0
static int g_profileVisible = 1; // v2.8.0: shown slots, max 8
static int g_profilesAfterTop = 0; // base Y below profile rows
static int g_autoSel = 0; // selected profile slot (moved up v2.8.0)
static HWND g_hAutoEnable, g_hAutoSelVal, g_hAutoList; // v1.9.3
static HWND g_hProfNameEdit = nullptr; // v1.9.4 rename field
static bool g_profNameTouchFocus = false; // tap -> touch keyboard
static bool g_profNameEditing = false; // v2.1.3 stick A opened keyboard
static HWND g_lastFg = nullptr; // foreground window before panel opened
// A crashed/removed RTSS text-panel test could leave our
// slot behind; clear only that stale slot once at startup.
static void RtssStaleOsdClear(const char* why);
static const int FPS_VALUES[8] = {0, 30, 40, 50, 60, 90, 120, 144};
static int g_fpsLimit = -1; // -1 = unknown/unreadable
static int g_fanInitial[10] = {44, 48, 55, 60, 71, 79, 87, 87, 100, 100};
static bool g_fanLoaded = false;
static HFONT g_font, g_fontBold, g_fontTitle, g_fontSection; // section headers = body+3 bold (v1.6)
static HBRUSH g_brBg;
static HBRUSH PanelBgBrush(); // opaque theme bg, defined below
static long g_curMode = -1;
static bool g_quitting = false;
static int g_panelWidth = 440;
// Test (kossmonavt feedback 2027-01-01): start screen choice.
// 0 = tiles first when the panel opens (default, quick actions
// are the daily path), 1 = sections as before. Choice persists
// in ini once made; absent key = tiles.
static int g_startScreen = 0;
// Test: panel background transparency percent, 0 = opaque as
// before, capped at 60. Only the background goes translucent;
// text and controls stay fully opaque (see ApplyPanelTransparency).
static int g_panelTransparency = 0;
// Test (kossmonavt feedback): header style. 0 = info cards
// (default being evaluated), 1 = plain lines as before.
// Choice persists in ini once made; absent key = cards.
static int g_headerStyle = 0;
static void SetHeaderCard(int idx, const std::wstring& label,
                          const std::wstring& value); // below
static const int g_panelScale = 105; // fixed panel scale % (v1.8, setting removed)
static double PanelScaleF() { return g_panelScale / 100.0; }
static int PanelFontPx() { int px = (int)(16 * PanelScaleF() + 0.5);
    return px < 11 ? 11 : px; }
static int EffectivePanelWidth(); // g_panelWidth * scale, clamped
// v2.6.0: monitor work area in physical pixels. The process is
// per-monitor DPI aware v2, so rcWork/SetWindowPos coordinates are
// physical at any Windows scale (100/125/150/...): docking math
// must come from the monitor, never from a cached resolution.
static RECT PanelWorkArea() {
    HMONITOR mon = g_hwnd
        ? MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTOPRIMARY)
        : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{}; mi.cbSize = sizeof(mi);
    if (mon && GetMonitorInfoW(mon, &mi)) return mi.rcWork;
    RECT work{}; SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    return work;
}
static void DockPanelRight(const char* why); // defined below
static std::vector<int> g_sepBaseY; // section separator base Ys (v1.6)
static std::vector<int> g_sepDrawY; // separator Ys after collapse offsets, scaled (v1.8)
// v1.8: collapsible sections (accordion). Only headers visible when
// collapsed; tap header/arrow to expand items downward.
static const int SECTION_COUNT = 13; // v2.5.7: Tools section removed
static const char* SECTION_KEYS[SECTION_COUNT] = {
    "tiles","tdp","epp","fps","fan","display","overlay","gamepad",
    "quick","profiles","sessions","appearance","advanced"};
static bool g_sectionExpandedInit[SECTION_COUNT] =
    {false,false,false,false,false,false,false,false,false,false,false,false,false}; // v2.8.0: tiles collapsed by default
struct SectionInfo {
    HWND header = nullptr, arrow = nullptr;
    int headerTop = 0, blockTop = 0, headerBottom = 0;
    int expandedH = 0, collapsedH = 0;
    bool expanded = false;
};
static std::vector<SectionInfo> g_sections;
static int g_baseContentH = 0, g_baseViewTop = 138, g_bottomH = 80;

// v2.4.8: customizable tiles of frequent functions, first
// section, 3 per row, count user-configurable (max 12),
// blue = function on. Function indices are stable; ini stores
// string keys. Implementation lives before AutoSetupLunaControl.
static const int TILE_MAX = 12;
static const int TILE_FUNC_COUNT = 37; // v2.9.0 +rsr/ris tiles // v2.8.0 +profile5..8 tiles
static HWND g_hTile[TILE_MAX] = {};
static HWND g_hTileAdd = nullptr, g_hTileEdit = nullptr;
static HWND g_hTilePrev = nullptr, g_hTileNext = nullptr;
static HWND g_hTileRemove = nullptr, g_hTileEditLabel = nullptr;
static int g_tileCount = 6;
static int g_tileFunc[TILE_MAX] = {0, 2, 1, 3, 7, 8, 0, 0, 0, 0, 0, 0};
static bool g_tilesEditing = false;
static int g_tileSel = 0;
static int g_tilesAddRowTop = 0; // base Y of add/edit row
static void TilesRefresh();
static void TilesLoadIni();
static void TilesSaveIni();
static void TilesResetDefaults();
static bool TileIdActive(int id);
static int TilesLayoutDelta();
static void TileCycleFunc(int idx, int dir);

static const wchar_t* ModeName(long m) {
    switch (m) {
        case MODE_QUIET: return L"Quiet";
        case MODE_BALANCED: return L"Balanced";
        case MODE_PERF: return L"Performance";
        case MODE_CUSTOM: return L"Custom";
        default: return L"--";
    }
}
static void SetStatus(const std::wstring& s) {
    if (g_hStatus) {
        SetWindowTextW(g_hStatus, s.c_str());
        InvalidateRect(g_hStatus, nullptr, TRUE);
        UpdateWindow(g_hStatus);
    }
}
static void RefreshModeButtons() {
    const long modes[4] = {MODE_QUIET, MODE_BALANCED, MODE_PERF, MODE_CUSTOM};
    for (int i = 0; i < 4; i++) InvalidateRect(g_hModeBtn[i], nullptr, TRUE);
    wchar_t buf[64];
    swprintf(buf, 64, T(L"Режим: %s"), ModeName(g_curMode));
    SetWindowTextW(g_hModeLabel, buf);
    SetHeaderCard(3, T(L"Режим"), ModeName(g_curMode)); // test card
    (void)modes;
}
static int SliderVal(HWND h) { return (int)SendMessageW(h, TBM_GETPOS, 0, 0); }
static void UpdateLimitLabels() {
    wchar_t b[32];
    swprintf(b, 32, T(L"%d Вт"), SliderVal(g_hSpl));  SetWindowTextW(g_hSplVal, b);
    swprintf(b, 32, T(L"%d Вт"), SliderVal(g_hSppt)); SetWindowTextW(g_hSpptVal, b);
    swprintf(b, 32, T(L"%d Вт"), SliderVal(g_hFppt)); SetWindowTextW(g_hFpptVal, b);
}
// v1.4: sliders display the REAL limits of the selected mode,
// read from firmware per-mode feature codes (param 0x0101=SPPT,
// 0x0102=SPL, 0x0103=FPPT; mode byte 01 Quiet / 02 Balanced /
// 03 Performance / FF Custom), e.g. Quiet 8/8/20, Balanced
// 15/15/30, Performance 20/20/35. Moving a slider and pressing
// «Применить лимиты» still switches to Custom as before.
static unsigned long ModeLimitId(unsigned long param, long mode) {
    return (param << 16) | ((unsigned long)(mode & 0xFF) << 8);
}
static void SyncLimitSlidersToMode(long mode, const char* why) {
    if (mode != MODE_QUIET && mode != MODE_BALANCED &&
        mode != MODE_PERF && mode != MODE_CUSTOM) return;
    if (!g_hSpl || !g_hSppt || !g_hFppt) return;
    long spl = GetFeature(ModeLimitId(0x0102, mode));
    long sppt = GetFeature(ModeLimitId(0x0101, mode));
    long fppt = GetFeature(ModeLimitId(0x0103, mode));
    Log("sync limit sliders (%s): mode=%ld SPL=%ld SPPT=%ld FPPT=%ld",
        why, mode, spl, sppt, fppt);
    if (spl >= 5 && spl <= 30) SendMessageW(g_hSpl, TBM_SETPOS, TRUE, spl);
    if (sppt >= 5 && sppt <= 35) SendMessageW(g_hSppt, TBM_SETPOS, TRUE, sppt);
    if (fppt >= 5 && fppt <= 41) SendMessageW(g_hFppt, TBM_SETPOS, TRUE, fppt);
    UpdateLimitLabels();
}
static void UpdateEppLabel() {
    wchar_t b[32];
    swprintf(b, 32, L"%d", SliderVal(g_hEpp));
    SetWindowTextW(g_hEppVal, b);
}
static void UpdateThreadsLabel() {
    if (!g_hThreads || !g_hThreadsVal) return;
    int v = SliderVal(g_hThreads);
    int logical = LogicalProcessors();
    wchar_t b[64];
    if (v >= logical) swprintf(b, 64, L"%d · %s", logical, T(L"Без лимита"));
    else swprintf(b, 64, L"%d/%d · %d%%", v, logical,
                  ThreadsToPercent(v, logical));
    SetWindowTextW(g_hThreadsVal, b);
}
// v2.1.3: slider/label always reflect the system value. Before,
// neither startup nor panel-open synced them: label stayed "--"
// and slider sat at max whatever the real cap was.
static void SyncThreadsUi(const char* why) {
    if (!g_hThreads) return;
    int th = ReadCpuThreads();
    int pct = ReadCpuThreadsPct();
    DWORD minAc = 0xFFFFFFFF, minDc = 0xFFFFFFFF;
    DWORD maxAc = 0xFFFFFFFF, maxDc = 0xFFFFFFFF;
    ReadPowerSettingAcDc(GUID_CPMIN, &minAc, &minDc);
    ReadPowerSettingAcDc(GUID_CPMAX, &maxAc, &maxDc);
    Log("cpu threads sync (%s): threads=%d pct=%d onAC=%d min=%lu/%lu max=%lu/%lu",
        why, th, pct, OnAcPower() ? 1 : 0, minAc, minDc, maxAc, maxDc);
    if (th > 0) SendMessageW(g_hThreads, TBM_SETPOS, TRUE, th);
    UpdateThreadsLabel();
}

// ---------- gamepad (Legion Go controllers, HID) ----------
// Protocol from open-source GoTweaks (MIT, corando98/GoTweaks,
// LegionGoController.cs), cross-checked with LLG_Dev_scripts
// legion_configurator.py. Vendor HID interface: VID 0x17EF,
// PID 0x61EB on this device ((pid & 0xFFF0) == 0x61E0), usage
// page 0xFFA0, output report ID 0x05, 64-byte reports, zero
// padded, no checksum. Controllers: left=0x03, right=0x04.
//   vibration level : 05 06 67 02 [ctrl] [0=off,1=weak,2=med,3=strong] 01
//   vibration mode  : 05 00 06 04 03 [1..5] — NOT written any
//                     more (v2.9.0: modes removed, firmware value
//                     left as the user has it)
//   touchpad on/off : 05 06 6B 02 04 [0/1] 01
//   touchpad vib    : 05 00 06 06 00 [1=off,2=low,3=med,4=high]
//   light on/off    : 05 06 70 02 [ctrl] [0/1] 01
//   light profile   : 05 0C 72 01 [ctrl] [mode 1..4] R G B
//                     [brightness 0..100] [speed raw=100-pct] [profile=3] 01
//   light load      : 05 06 73 02 [ctrl] [profile=3] 01
//   status query    : 05 B0 01 00 ; reply input report
//                     04 00 B0 01 00 .. [8..10]=RGB [11]=brightness
//                     [12]=mode-1 (0xFF=light off) [13]=speed raw
//                     [15]=vibration (2=weak,3=med,4=strong)
//                     [18]=touchpad (1=on,2=off) [21]/[22]=battery L/R
//                     [28..31]=firmware version bytes
// Button remap (v0.8, GoTweaks LegionManager.SetButtonMappingAdvanced
// + LegionGoController, cross-checked LLG_Dev_scripts):
//   buttons: Y1=0x1C,Y2=0x1D on left (0x03); Y3=0x1E,M2=0x21,
//            M3=0x22 on right (0x04)
//   advanced: 05 00 12 0A [ctrl] 01 11 01 [btn] [type] [map..]
//             type 1=gamepad action, 2=keyboard HID usage,
//             3=mouse button; zero padded to 64
//   clear/default: same with type=01 and no map bytes
//   disabled: simple 05 07 6C 02 [ctrl] [btn] 00 01
//   gamepad actions: L3=03 R3=08 Dpad 0D..10 A=12 B=13 X=14
//             Y=15 LB=16 LT=17 RB=18 RT=19 View=23 Menu=24
//   No readback of current mappings exists: UI shows the values
//   saved in lunacontrol.ini [remap], written only on success.
//   stick deadzone: 05 06 3F 06 [ctrl] [0..50, default 4] 01
static HANDLE g_hid = INVALID_HANDLE_VALUE;
// Serializes g_hid use: the self-check thread now also writes
// (saved sleep re-apply), UI thread writes/closes as before.
static SRWLOCK g_hidLock = SRWLOCK_INIT;
static std::wstring g_hidPath;
struct GpState {
    bool present = false;   // vendor HID interface enumerated (v1.8.5)
    bool hidPresent = false;
    bool xinputPresent = false;
    int mode = 0; // 0 none, 1 gamepad, 2 keyboard/mouse, 3 XInput only
    int vib = 1;        // 0..3 setter level, v2.4.7 fresh default weak
    bool light = true;
    int bright = 100;   // 0..100
    int r = 255, g = 255, b = 255;
    int lmode = 1;      // 1..4 setter mode
    int speed = 50;     // percent
    bool touch = true;
    int tpVib = 2;      // 1..4 (1=off,2=weak), v2.4.7 fresh default weak
    int remap[5] = {0, 0, 0, 0, 0}; // index into REMAP_ACTIONS, ini
    int dzL = 4, dzR = 4; // stick deadzone percent 0..50
    int sleepMin = -1; // test: controller sleep minutes, -1 = not set in LunaControl, 0 = never
    int legion[2] = {1, 5}; // Legion L=panel, R=keyboard (v0.9.1 defaults)
    int legionLong[2] = {2, 0}; // v1.9.1: L long=overlay, R long=nothing
    int batL = -1, batR = -1;
    char fw[16] = "";
};
static GpState g_gp;
// Battery from A1 reports, updated by the Legion listener thread
// (v1.8.5): detection must not depend on catching an A1 report
// inside a short query window on the UI thread.
static volatile LONG g_gpBatLAtomic = -1, g_gpBatRAtomic = -1;

static int IniGetInt(const char* sec, const char* key, int def) {
    std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
    char buf[32] = {};
    GetPrivateProfileStringA(sec, key, "", buf, sizeof(buf),
                             ToUtf8(ini.c_str()).c_str());
    return buf[0] ? atoi(buf) : def;
}
static bool IniHasKey(const char* sec, const char* key) {
    std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
    char buf[32] = {};
    GetPrivateProfileStringA(sec, key, "", buf, sizeof(buf),
                             ToUtf8(ini.c_str()).c_str());
    return buf[0] != 0;
}
static void IniSetInt(const char* sec, const char* key, int v) {
    std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
    char buf[32]; snprintf(buf, sizeof(buf), "%d", v);
    WritePrivateProfileStringA(sec, key, buf, ToUtf8(ini.c_str()).c_str());
}
// ---- warm screen filter (v2.0.1, roadmap second item 7) ----
// Evening gamma filter via SetDeviceGammaRamp on the primary
// display: red untouched, green slightly reduced, blue reduced
// most, scaled by intensity 0..100%. The original ramp is
// captured before the first change and restored verbatim on
// disable/exit, so the filter is fully reversible. Gamma acts
// on display output only: screenshots keep normal colors.
// Windows/drivers reject extreme ramps, so the blue floor is
// 45% and any rejection is logged + reported, never forced.
static bool g_warmEnabled = false;
static int g_warmIntensity = 50; // 0..100
static WORD g_warmOrigRamp[3][256];
static bool g_warmOrigCaptured = false;
static bool g_warmApplied = false;
static int g_warmEffective = 0; // intensity the driver accepted
static bool WarmCaptureOrig() {
    if (g_warmOrigCaptured) return true;
    HDC dc = GetDC(nullptr);
    if (!dc) { Log("warm filter: GetDC failed err=%lu", GetLastError()); return false; }
    BOOL ok = GetDeviceGammaRamp(dc, g_warmOrigRamp);
    DWORD err = ok ? 0 : GetLastError();
    ReleaseDC(nullptr, dc);
    Log("warm filter: capture original ramp ok=%d err=%lu", ok ? 1 : 0, err);
    g_warmOrigCaptured = ok != FALSE;
    return g_warmOrigCaptured;
}
static bool WarmSetRamp(WORD ramp[3][256], const char* what) {
    HDC dc = GetDC(nullptr);
    if (!dc) { Log("warm filter %s: GetDC failed err=%lu", what, GetLastError()); return false; }
    BOOL ok = SetDeviceGammaRamp(dc, ramp);
    DWORD err = ok ? 0 : GetLastError();
    ReleaseDC(nullptr, dc);
    Log("warm filter %s ok=%d err=%lu", what, ok ? 1 : 0, err);
    return ok != FALSE;
}
// Apply current g_warmEnabled/g_warmIntensity. Returns success.
// v2.6.2 (user log 2026-12-29): the driver rejects the 100%
// ramp (blue x0.45) with ok=0 err=0 while 80% (blue x0.56) is
// accepted. The tile then showed "off" while the screen stayed
// warm at 80%. Fixes: blue floor raised to 50%, a rejected ramp
// retries progressively weaker until the driver accepts, a total
// failure restores the original ramp, and switching off always
// writes the original ramp back (identity as last resort), so
// "off" on the tile always means normal color on screen.
static bool WarmApply(const char* why) {
    if (!WarmCaptureOrig()) return false;
    if (!g_warmEnabled || g_warmIntensity <= 0) {
        bool ok = WarmSetRamp(g_warmOrigRamp, "restore original");
        if (!ok) {
            static WORD ident[3][256];
            for (int c = 0; c < 3; c++)
                for (int i = 0; i < 256; i++) ident[c][i] = (WORD)(i * 257);
            ok = WarmSetRamp(ident, "restore identity");
        }
        if (ok) { g_warmApplied = false; g_warmEffective = 0; }
        Log("warm filter restore (%s) ok=%d", why, ok ? 1 : 0);
        return ok;
    }
    static WORD ramp[3][256];
    const double scales[6] = {1.0, 0.9, 0.8, 0.7, 0.6, 0.5};
    for (int a = 0; a < 6; a++) {
        double t = g_warmIntensity / 100.0 * scales[a];
        double gMul = 1.0 - 0.15 * t; // green -> 85% at full
        double bMul = 1.0 - 0.50 * t; // blue  -> 50% at full
        for (int i = 0; i < 256; i++) {
            ramp[0][i] = g_warmOrigRamp[0][i];
            ramp[1][i] = (WORD)(g_warmOrigRamp[1][i] * gMul + 0.5);
            ramp[2][i] = (WORD)(g_warmOrigRamp[2][i] * bMul + 0.5);
        }
        bool ok = WarmSetRamp(ramp, "apply");
        Log("warm filter apply (%s) intensity=%d scale=%.1f gMul=%.2f bMul=%.2f ok=%d",
            why, g_warmIntensity, scales[a], gMul, bMul, ok ? 1 : 0);
        if (ok) {
            g_warmApplied = true;
            g_warmEffective = (int)(g_warmIntensity * scales[a] + 0.5);
            return true;
        }
    }
    // Driver rejected every strength: hand the display back its
    // original ramp instead of leaving the previous warm state
    // under an "off" label.
    bool ok = WarmSetRamp(g_warmOrigRamp, "restore after reject");
    if (ok) { g_warmApplied = false; g_warmEffective = 0; }
    Log("warm filter apply (%s) rejected at all strengths, restore ok=%d",
        why, ok ? 1 : 0);
    return false;
}
static void WarmSaveIni() {
    IniSetInt("display", "warm_enabled", g_warmEnabled ? 1 : 0);
    IniSetInt("display", "warm_filter", g_warmIntensity);
}
static void WarmLoadIni() {
    g_warmEnabled = IniGetInt("display", "warm_enabled", 0) != 0;
    g_warmIntensity = IniGetInt("display", "warm_filter", 50);
    if (g_warmIntensity < 0) g_warmIntensity = 0;
    if (g_warmIntensity > 100) g_warmIntensity = 100;
    Log("warm filter ini: enabled=%d intensity=%d",
        g_warmEnabled ? 1 : 0, g_warmIntensity);
}
static void WarmSyncUi() {
    if (g_hWarmEnable)
        SendMessageW(g_hWarmEnable, BM_SETCHECK,
                     g_warmEnabled ? BST_CHECKED : BST_UNCHECKED, 0);
    if (g_hWarmSlider)
        SendMessageW(g_hWarmSlider, TBM_SETPOS, TRUE, g_warmIntensity);
    if (g_hWarmVal) {
        wchar_t b[16]; swprintf(b, 16, L"%d%%", g_warmIntensity);
        SetWindowTextW(g_hWarmVal, b);
    }
}
// Startup: capture the untouched ramp first, then re-apply the
// saved filter if it was left enabled.
static void WarmInit() {
    WarmCaptureOrig();
    WarmLoadIni();
    WarmSyncUi();
    if (g_warmEnabled && g_warmIntensity > 0) WarmApply("startup");
}
// Exit path: always hand the display back its original ramp.
static void WarmShutdown() {
    if (g_warmApplied && g_warmOrigCaptured)
        WarmSetRamp(g_warmOrigRamp, "restore on exit");
    g_warmApplied = false;
}
static void GpSaveIni() {
    IniSetInt("gamepad", "vib", g_gp.vib);
    IniSetInt("gamepad", "light", g_gp.light ? 1 : 0);
    IniSetInt("gamepad", "bright", g_gp.bright);
    IniSetInt("gamepad", "r", g_gp.r);
    IniSetInt("gamepad", "g", g_gp.g);
    IniSetInt("gamepad", "b", g_gp.b);
    IniSetInt("gamepad", "lmode", g_gp.lmode);
    IniSetInt("gamepad", "touch", g_gp.touch ? 1 : 0);
    IniSetInt("gamepad", "tpvib", g_gp.tpVib);
    IniSetInt("gamepad", "dzl", g_gp.dzL);
    IniSetInt("gamepad", "dzr", g_gp.dzR);
    if (g_gp.sleepMin >= 0)
        IniSetInt("gamepad", "sleep_min", g_gp.sleepMin);
}
static void GpLoadIni() {
    g_gp.vib = IniGetInt("gamepad", "vib", 1); // v2.4.7
    // Old ini key "vibmode" is ignored: vibration modes were
    // removed (v2.9.0), the firmware mode is left untouched.
    g_gp.light = IniGetInt("gamepad", "light", 0) != 0; // v1.4: default OFF, checkbox must not glow when lighting is off
    g_gp.bright = IniGetInt("gamepad", "bright", 100);
    g_gp.r = IniGetInt("gamepad", "r", 255);
    g_gp.g = IniGetInt("gamepad", "g", 255);
    g_gp.b = IniGetInt("gamepad", "b", 255);
    g_gp.lmode = IniGetInt("gamepad", "lmode", 1);
    g_gp.touch = IniGetInt("gamepad", "touch", 1) != 0;
    g_gp.tpVib = IniGetInt("gamepad", "tpvib", 2); // v2.4.7
    g_gp.dzL = IniGetInt("gamepad", "dzl", 4);
    g_gp.dzR = IniGetInt("gamepad", "dzr", 4);
    g_gp.sleepMin = IniGetInt("gamepad", "sleep_min", -1);
    if (g_gp.sleepMin < -1 || g_gp.sleepMin > 60) g_gp.sleepMin = -1;
    InterlockedExchange(&g_gpSleepMinAtomic, g_gp.sleepMin);
    static const char* rk[5] = {"y1", "y2", "y3", "m2", "m3"};
    for (int i = 0; i < 5; i++) g_gp.remap[i] = IniGetInt("remap", rk[i], 0);
    g_gp.legion[0] = IniGetInt("legion", "l", 1);
    g_gp.legion[1] = IniGetInt("legion", "r", 5);
    g_gp.legionLong[0] = IniGetInt("legion", "l_long", 2);
    g_gp.legionLong[1] = IniGetInt("legion", "r_long", 0);
    // v0.9.1 defaults migration: Legion R was overlay (2) by
    // default in v0.9; user wants keyboard (5) — on a portable
    // console it is used far more often. Apply once, only if
    // the value still equals the old default; later explicit
    // user changes are respected (marker legion_defaults_v=2).
    if (IniGetInt("legion", "legion_defaults_v", 0) < 2) {
        if (g_gp.legion[1] == 2) {
            g_gp.legion[1] = 5;
            IniSetInt("legion", "r", 5);
            Log("legion defaults migration: R overlay -> keyboard");
        }
        IniSetInt("legion", "legion_defaults_v", 2);
    }
}
static void RemapSaveIni() {
    static const char* rk[5] = {"y1", "y2", "y3", "m2", "m3"};
    for (int i = 0; i < 5; i++) IniSetInt("remap", rk[i], g_gp.remap[i]);
}

// Activation button/mode names shared by the stick cursor
// (the gyro mouse that introduced them was removed in v2.8.0).
static const wchar_t* ACT_BTN_NAMES[8] = {
    L"Нет (всегда)", L"Y1", L"Y2", L"Y3", L"M2", L"M3", L"LT", L"RT"};
static const wchar_t* ACT_MODE_NAMES[2] = {L"Удержание", L"Переключатель"};
static int ClampLong(LONG v, int lo, int hi) {
    return v < lo ? lo : (v > hi ? hi : (int)v);
}

// ---- stick cursor (v2.6.3, LT/RT clicks v2.6.4) ----
// One stick drives the cursor (user idea 2026-12-29);
// LT/RT click the mouse buttons (v2.6.4, his request).
// Activation model: button / hold-or-toggle /
// activation delay, paused
// while the panel is open. Settings are LONGs: written on
// the UI thread, read by the cursor thread every poll.
struct StickCursorCfg {
    volatile LONG enabled = 0;
    volatile LONG stick = 1;    // 0 left, 1 right (fresh default)
    volatile LONG sensX = 70;   // 0..300, 100 = 1200 px/s at full tilt
    volatile LONG sensY = 70;
    volatile LONG deadzone = 12; // percent of stick travel, 0..50
    volatile LONG actBtn = 0;   // 0 none,1 Y1,2 Y2,3 Y3,4 M2,5 M3,6 LT,7 RT
    volatile LONG actMode = 0;  // 0 hold, 1 toggle
    volatile LONG actDelay = 3; // tenths of a second 0..30
    volatile LONG clicks = 1;   // v2.6.4: 0 off, 1 LT=left RT=right,
                                // 2 swapped; fresh/existing default 1
};
static StickCursorCfg g_sc;
static const wchar_t* SC_STICK_NAMES[2] = {L"Левый", L"Правый"};
static const wchar_t* SC_CLICKS_NAMES[3] = {
    L"Выкл", L"LT — левая, RT — правая", L"LT — правая, RT — левая"};
static void StickCursorSaveIni() {
    IniSetInt("stickcursor", "enabled", (int)g_sc.enabled);
    IniSetInt("stickcursor", "stick", (int)g_sc.stick);
    IniSetInt("stickcursor", "sensx", (int)g_sc.sensX);
    IniSetInt("stickcursor", "sensy", (int)g_sc.sensY);
    IniSetInt("stickcursor", "deadzone", (int)g_sc.deadzone);
    IniSetInt("stickcursor", "actbtn", (int)g_sc.actBtn);
    IniSetInt("stickcursor", "actmode", (int)g_sc.actMode);
    IniSetInt("stickcursor", "actdelay", (int)g_sc.actDelay);
    IniSetInt("stickcursor", "clicks", (int)g_sc.clicks); // v2.6.4
}
static void StickCursorLoadIni() {
    g_sc.enabled = IniGetInt("stickcursor", "enabled", 0) ? 1 : 0;
    g_sc.stick = IniGetInt("stickcursor", "stick", 1) ? 1 : 0;
    g_sc.sensX = ClampLong(IniGetInt("stickcursor", "sensx", 70), 0, 300);
    g_sc.sensY = ClampLong(IniGetInt("stickcursor", "sensy", 70), 0, 300);
    g_sc.deadzone = ClampLong(IniGetInt("stickcursor", "deadzone", 12), 0, 50);
    g_sc.actBtn = ClampLong(IniGetInt("stickcursor", "actbtn", 0), 0, 7);
    g_sc.actMode = IniGetInt("stickcursor", "actmode", 0) ? 1 : 0;
    g_sc.actDelay = ClampLong(IniGetInt("stickcursor", "actdelay", 3), 0, 30);
    // v2.6.4: clicks default on (LT=left, RT=right) also for
    // an existing ini without the key, as the user asked.
    g_sc.clicks = ClampLong(IniGetInt("stickcursor", "clicks", 1), 0, 2);
    Log("stick cursor ini: enabled=%ld stick=%ld sens=%ld/%ld dz=%ld act=%ld mode=%ld delay=%ld clicks=%ld",
        g_sc.enabled, g_sc.stick, g_sc.sensX, g_sc.sensY,
        g_sc.deadzone, g_sc.actBtn, g_sc.actMode, g_sc.actDelay,
        g_sc.clicks);
}
static void StickCursorSyncUi() {
    if (g_hScEnable)
        SendMessageW(g_hScEnable, BM_SETCHECK,
                     g_sc.enabled ? BST_CHECKED : BST_UNCHECKED, 0);
    if (g_hScSensX) SendMessageW(g_hScSensX, TBM_SETPOS, TRUE, g_sc.sensX);
    if (g_hScSensY) SendMessageW(g_hScSensY, TBM_SETPOS, TRUE, g_sc.sensY);
    if (g_hScDz) SendMessageW(g_hScDz, TBM_SETPOS, TRUE, g_sc.deadzone);
    if (g_hScActDelay) SendMessageW(g_hScActDelay, TBM_SETPOS, TRUE, g_sc.actDelay);
    wchar_t b[32];
    if (g_hScSensXVal) { swprintf(b, 32, L"%ld", g_sc.sensX);
                         SetWindowTextW(g_hScSensXVal, b); }
    if (g_hScSensYVal) { swprintf(b, 32, L"%ld", g_sc.sensY);
                         SetWindowTextW(g_hScSensYVal, b); }
    if (g_hScDzVal) { swprintf(b, 32, L"%ld%%", g_sc.deadzone);
                      SetWindowTextW(g_hScDzVal, b); }
    if (g_hScActDelayVal) {
        int d = ClampLong(g_sc.actDelay, 0, 30);
        if (g_lang == 1) swprintf(b, 32, L"%d.%d s", d / 10, d % 10);
        else swprintf(b, 32, L"%d,%d \u0441", d / 10, d % 10);
        SetWindowTextW(g_hScActDelayVal, b);
    }
    if (g_hScStickVal) SetWindowTextW(g_hScStickVal, T(SC_STICK_NAMES[g_sc.stick ? 1 : 0]));
    if (g_hScActVal) SetWindowTextW(g_hScActVal, T(ACT_BTN_NAMES[ClampLong(g_sc.actBtn,0,7)]));
    if (g_hScModeVal) SetWindowTextW(g_hScModeVal, T(ACT_MODE_NAMES[g_sc.actMode ? 1 : 0]));
    if (g_hScClicksVal) SetWindowTextW(g_hScClicksVal,
        T(SC_CLICKS_NAMES[ClampLong(g_sc.clicks, 0, 2)]));
    // v2.6.4: honest conflict note - a trigger that is the
    // activation button does not click (see the thread).
    if (g_hScClicksWarn) SetWindowTextW(g_hScClicksWarn,
        (g_sc.clicks != 0 && g_sc.actBtn == 6)
            ? T(L"LT занята активацией: её клик отключён, второй триггер кликает как обычно")
        : (g_sc.clicks != 0 && g_sc.actBtn == 7)
            ? T(L"RT занята активацией: её клик отключён, второй триггер кликает как обычно")
            : L"");
}

// hid.dll loaded dynamically (no import lib needed).
typedef void (WINAPI* HidGuidFn)(GUID*);
typedef BOOL (WINAPI* HidAttrFn)(HANDLE, void*);
typedef BOOL (WINAPI* HidPrepFn)(HANDLE, void**);
typedef LONG (WINAPI* HidCapsFn)(void*, void*);
typedef BOOL (WINAPI* HidFreeFn)(void*);
typedef BOOL (WINAPI* HidFeatureFn)(HANDLE, void*, ULONG);
struct HidFns { HidGuidFn guid; HidAttrFn attr; HidPrepFn prep; HidCapsFn caps; HidFreeFn free;
                HidFeatureFn setFeature; HidFeatureFn getFeature; };
static const HidFns* HidLoad() {
    static HidFns f{}; static bool tried = false;
    if (!tried) {
        tried = true;
        HMODULE h = LoadLibraryW(L"hid.dll");
        if (h) {
            f.guid = (HidGuidFn)GetProcAddress(h, "HidD_GetHidGuid");
            f.attr = (HidAttrFn)GetProcAddress(h, "HidD_GetAttributes");
            f.prep = (HidPrepFn)GetProcAddress(h, "HidD_GetPreparsedData");
            f.caps = (HidCapsFn)GetProcAddress(h, "HidP_GetCaps");
            f.free = (HidFreeFn)GetProcAddress(h, "HidD_FreePreparsedData");
            f.setFeature = (HidFeatureFn)GetProcAddress(h, "HidD_SetFeature");
            f.getFeature = (HidFeatureFn)GetProcAddress(h, "HidD_GetFeature");
        }
        Log("hid.dll fns guid=%d attr=%d prep=%d caps=%d setFeature=%d getFeature=%d",
            f.guid ? 1 : 0, f.attr ? 1 : 0, f.prep ? 1 : 0, f.caps ? 1 : 0,
            f.setFeature ? 1 : 0, f.getFeature ? 1 : 0);
    }
    return (f.guid && f.attr && f.prep && f.caps && f.free) ? &f : nullptr;
}
static void HidCloseLocked() { // caller holds g_hidLock
    if (g_hid != INVALID_HANDLE_VALUE) { CloseHandle(g_hid); g_hid = INVALID_HANDLE_VALUE; }
    g_hidPath.clear();
}
static void HidClose() {
    AcquireSRWLockExclusive(&g_hidLock);
    HidCloseLocked();
    ReleaseSRWLockExclusive(&g_hidLock);
}
struct HidIface {
    std::wstring path;
    USHORT pid = 0, inLen = 0, outLen = 0, featLen = 0;
};
// All Lenovo vendor interfaces (VID 0x17EF, usage page 0xFFA0).
// v0.5 status-query variants try the other interfaces too, since
// b0:01 went unanswered on the write interface (85 reports seen
// in 2 s, none matching).
static std::vector<HidIface> HidEnumerate(bool quiet = false) {
    std::vector<HidIface> out;
    const HidFns* f = HidLoad();
    if (!f) return out;
    GUID guid; f->guid(&guid);
    HDEVINFO devs = SetupDiGetClassDevsW(&guid, nullptr, nullptr,
                                         DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devs == INVALID_HANDLE_VALUE) {
        Log("gamepad SetupDiGetClassDevs err=%lu", GetLastError());
        return out;
    }
    for (DWORD i = 0;; i++) {
        SP_DEVICE_INTERFACE_DATA dia{}; dia.cbSize = sizeof(dia);
        if (!SetupDiEnumDeviceInterfaces(devs, nullptr, &guid, i, &dia)) break;
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(devs, &dia, nullptr, 0, &need, nullptr);
        if (!need) continue;
        std::vector<BYTE> buf(need);
        auto* det = (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)buf.data();
        det->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(devs, &dia, det, need, nullptr, nullptr))
            continue;
        // v1.8.5: only open Lenovo devices (path carries VID);
        // periodic presence polls must stay cheap and must not
        // disturb unrelated HID devices.
        {
            std::wstring low = det->DevicePath;
            for (auto& ch : low) if (ch >= L'A' && ch <= L'Z') ch += 32;
            if (low.find(L"vid_17ef") == std::wstring::npos) continue;
        }
        HANDLE h = CreateFileW(det->DevicePath, GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        struct { ULONG Size; USHORT VendorID, ProductID, VersionNumber; } at{};
        at.Size = sizeof(at);
        if (f->attr(h, &at) && at.VendorID == 0x17EF) {
            void* prep = nullptr;
            if (f->prep(h, &prep) && prep) {
                BYTE caps[128] = {};
                if (f->caps(prep, caps) >= 0) {
                    USHORT usagePage = *(USHORT*)(caps + 2);
                    bool match = usagePage == 0xFFA0;
                    if (!quiet) Log("gamepad candidate vid=%04X pid=%04X usagePage=%04X inLen=%u outLen=%u featLen=%u match=%d",
                        at.VendorID, at.ProductID, usagePage,
                        *(USHORT*)(caps + 4), *(USHORT*)(caps + 6),
                        *(USHORT*)(caps + 8), match ? 1 : 0);
                    if (match) {
                        HidIface ifc;
                        ifc.path = det->DevicePath;
                        ifc.pid = at.ProductID;
                        ifc.inLen = *(USHORT*)(caps + 4);
                        ifc.outLen = *(USHORT*)(caps + 6);
                        ifc.featLen = *(USHORT*)(caps + 8);
                        out.push_back(ifc);
                    }
                }
                f->free(prep);
            }
        }
        CloseHandle(h);
    }
    SetupDiDestroyDeviceInfoList(devs);
    return out;
}
static HANDLE HidOpenPath(const std::wstring& path) {
    return CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                       OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
}
static bool HidOpen() {
    if (g_hid != INVALID_HANDLE_VALUE) return true;
    auto ifaces = HidEnumerate();
    const HidIface* pick = nullptr;
    for (auto& i : ifaces)
        if ((i.pid & 0xFFF0) == 0x61E0 || (i.pid & 0xFFF0) == 0x6180) { pick = &i; break; }
    if (!pick && !ifaces.empty()) pick = &ifaces[0];
    if (!pick) { Log("gamepad HID vendor interface not found"); return false; }
    HANDLE h = HidOpenPath(pick->path);
    if (h == INVALID_HANDLE_VALUE) {
        Log("gamepad HID open failed err=%lu", GetLastError());
        return false;
    }
    g_hid = h; g_hidPath = pick->path;
    Log("gamepad HID opened pid=%04X path=%s", pick->pid,
        ToUtf8(g_hidPath.c_str()).c_str());
    return true;
}
// Raw 64-byte report write to a specific handle (no report-id
// insertion). Used by status-query variants on other interfaces.
static bool HidWriteRaw(HANDLE h, const BYTE* rep, const char* what) {
    char hex[64] = {}; int hp = 0;
    for (int i = 0; i < 8 && hp < 56; i++)
        hp += snprintf(hex + hp, sizeof(hex) - hp, "%s%02X", i ? " " : "", rep[i]);
    OVERLAPPED ov{}; ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    DWORD written = 0;
    BOOL ok = WriteFile(h, rep, 64, &written, &ov);
    DWORD err = ok ? 0 : GetLastError();
    if (!ok && err == ERROR_IO_PENDING) {
        if (WaitForSingleObject(ov.hEvent, 1000) == WAIT_OBJECT_0)
            ok = GetOverlappedResult(h, &ov, &written, FALSE);
        else { CancelIo(h); err = WAIT_TIMEOUT; }
        if (!ok && err == ERROR_IO_PENDING) err = GetLastError();
    }
    CloseHandle(ov.hEvent);
    Log("gamepad %s write [%s ...] ok=%d written=%lu err=%lu",
        what, hex, ok ? 1 : 0, written, err);
    return ok != FALSE;
}
static bool HidWrite(const BYTE* data, int len, const char* what) {
    AcquireSRWLockExclusive(&g_hidLock);
    if (!HidOpen()) {
        ReleaseSRWLockExclusive(&g_hidLock);
        Log("gamepad %s: no HID device", what);
        return false;
    }
    BYTE rep[64] = {};
    rep[0] = 0x05;
    int n = len > 63 ? 63 : len;
    memcpy(rep + 1, data, n);
    bool ok = HidWriteRaw(g_hid, rep, what);
    if (!ok) HidCloseLocked(); // reopen next time (controllers detach)
    ReleaseSRWLockExclusive(&g_hidLock);
    return ok;
}
// One pending overlapped read, armed BEFORE the status query is
// written (v0.4 armed it after; the reply can be dropped/missed
// that way, and other input reports may arrive first).
struct HidPendingRead {
    HANDLE h = INVALID_HANDLE_VALUE;
    OVERLAPPED ov{};
    BYTE buf[64] = {};
    bool armed = false;
    bool Arm() {
        ov = {}; ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        DWORD read = 0;
        BOOL ok = ReadFile(h, buf, sizeof(buf), &read, &ov);
        if (ok) { SetEvent(ov.hEvent); armed = true; return true; }
        if (GetLastError() == ERROR_IO_PENDING) { armed = true; return true; }
        Log("gamepad read arm failed err=%lu", GetLastError());
        CloseHandle(ov.hEvent); ov.hEvent = nullptr;
        return false;
    }
    // Wait up to timeoutMs; on success returns bytes read (>0).
    int Wait(DWORD timeoutMs) {
        if (!armed) return -1;
        DWORD read = 0;
        if (WaitForSingleObject(ov.hEvent, timeoutMs) != WAIT_OBJECT_0)
            return 0; // still pending, caller may wait again / cancel
        BOOL ok = GetOverlappedResult(h, &ov, &read, FALSE);
        armed = false;
        CloseHandle(ov.hEvent); ov.hEvent = nullptr;
        if (!ok) { Log("gamepad read result err=%lu", GetLastError()); return -1; }
        return (int)read;
    }
    void Cancel() {
        if (!armed) return;
        CancelIoEx(h, &ov);
        DWORD read = 0;
        GetOverlappedResult(h, &ov, &read, TRUE);
        armed = false;
        CloseHandle(ov.hEvent); ov.hEvent = nullptr;
    }
};
static void LogReportHex(const char* tag, const BYTE* buf, int n) {
    char hex[64] = {}; int hp = 0;
    int m = n > 16 ? 16 : n;
    for (int i = 0; i < m && hp < 56; i++)
        hp += snprintf(hex + hp, sizeof(hex) - hp, "%s%02X", i ? " " : "", buf[i]);
    Log("gamepad %s report len=%d [%s]", tag, n, hex);
}
// Query b0:01 status; fills g_gp from the reply. False if absent.
// Baseline (GoTweaks flow): 05 B0 01 00 output report, reply parsed
// from the input-report stream. On this device the baseline went
// unanswered (v0.4.1 log: 85 reports in 2 s, none matching, one
// A1 battery report), so v0.5 tries variants in sequence, each
// with a bounded listen window and diagnostic logging:
//   (a) feature report via HidD_SetFeature [05 B0 01 00 ...]
//   (b) output report without the report-id byte [B0 01 00 ...]
//   (c) baseline query on the other Lenovo FFA0 interfaces
//   (d) baseline on the write interface (also collects A1)
// The first variant that answers is remembered and used alone
// afterwards. A1 battery reports remain the present/battery
// fallback; writes always use the proven write interface.
static int g_gpStatusVariant = -1; // 0 baseline,1 feature,2 noshift,3 other
static std::wstring g_gpStatusPath;
static bool CalParseStatusReport(const BYTE* buf, int n,
                                 const char* source); // v1.9.8
static bool GpParseReport(const BYTE* buf, int n, bool* gotA1, int seen) {
    if (CalParseStatusReport(buf, n, "status-query")) return false;
    if (n >= 32 && buf[0] == 0x04 && buf[1] == 0x00 && buf[2] == 0xB0 &&
        buf[3] == 0x01 && buf[4] == 0x00) {
        g_gp.present = true;
        g_gp.r = buf[8]; g_gp.g = buf[9]; g_gp.b = buf[10];
        g_gp.bright = buf[11] > 100 ? 100 : buf[11];
        g_gp.light = (buf[6] == 0x01 || buf[6] == 0x02)
                         ? buf[6] == 0x01 : buf[12] != 0xFF;
        if (buf[12] <= 3) g_gp.lmode = buf[12] + 1;
        int spd = 100 - buf[13]; g_gp.speed = spd < 0 ? 0 : (spd > 100 ? 100 : spd);
        int vib = buf[15] - 1; // 2=weak,3=med,4=strong -> setter 1..3
        g_gp.vib = vib < 0 ? 0 : (vib > 3 ? 3 : vib);
        g_gp.touch = buf[18] == 0x01;
        g_gp.batL = buf[21]; g_gp.batR = buf[22];
        snprintf(g_gp.fw, sizeof(g_gp.fw), "%02X%02X%02X%02X",
                 buf[30], buf[29], buf[28], buf[31]);
        Log("gamepad status rgb=%d,%d,%d bright=%d lightFlag=%d modeRaw=%02X speed=%d vibRaw=%d touch=%d batL=%d batR=%d fw=%s (reports seen=%d)",
            g_gp.r, g_gp.g, g_gp.b, g_gp.bright, buf[6], buf[12],
            g_gp.speed, buf[15], g_gp.touch ? 1 : 0, g_gp.batL,
            g_gp.batR, g_gp.fw, seen);
        return true;
    }
    if (n >= 7 && buf[0] == 0x04 && buf[1] == 0x00 && buf[2] == 0xA1) {
        if (buf[3] >= 1 && buf[3] <= 100) g_gp.batL = buf[3];
        if (buf[5] >= 1 && buf[5] <= 100) g_gp.batR = buf[5];
        *gotA1 = true;
    }
    return false;
}
// One status attempt on handle h. mode: 0 baseline, 1 feature,
// 2 no-report-id. Listens up to windowMs past other reports.
static bool GpStatusAttempt(HANDLE h, int mode, const char* name,
                            DWORD windowMs, bool* gotA1) {
    HidPendingRead rd; rd.h = h;
    if (!rd.Arm()) {
        Log("gamepad status variant %s: read arm failed", name);
        return false;
    }
    BYTE rep[64] = {};
    bool sent = false;
    if (mode == 1) {
        rep[0] = 0x05; rep[1] = 0xB0; rep[2] = 0x01; rep[3] = 0x00;
        const HidFns* f = HidLoad();
        if (f && f->setFeature) {
            BOOL ok = f->setFeature(h, rep, 64);
            Log("gamepad status variant %s: HidD_SetFeature [05 B0 01 00] ok=%d err=%lu",
                name, ok ? 1 : 0, ok ? 0 : GetLastError());
            sent = ok != FALSE;
        } else Log("gamepad status variant %s: HidD_SetFeature unavailable", name);
    } else if (mode == 2) {
        rep[0] = 0xB0; rep[1] = 0x01; rep[2] = 0x00;
        sent = HidWriteRaw(h, rep, "status-query-noshift");
    } else {
        rep[0] = 0x05; rep[1] = 0xB0; rep[2] = 0x01; rep[3] = 0x00;
        sent = HidWriteRaw(h, rep, "status-query");
    }
    if (!sent) { rd.Cancel(); return false; }
    DWORD deadline = GetTickCount() + windowMs;
    int seen = 0, logged = 0;
    while ((long)(deadline - GetTickCount()) > 0) {
        int n = rd.Wait(deadline - GetTickCount());
        if (n <= 0) break;
        seen++;
        bool a1Before = *gotA1;
        if (GpParseReport(rd.buf, n, gotA1, seen)) {
            Log("gamepad status variant %s: b0:01 reply received", name);
            return true;
        }
        if (logged < 5) {
            LogReportHex(*gotA1 && !a1Before ? "battery-a1" : "nonmatching",
                         rd.buf, n);
            logged++;
        }
        if (!rd.Arm()) break;
    }
    rd.Cancel();
    Log("gamepad status variant %s: no b0:01 reply (reports seen=%d, a1=%d)",
        name, seen, *gotA1 ? 1 : 0);
    return false;
}
// v1.8.5 detection fix: presence = vendor HID interface is
// enumerated. Before, present depended on catching an A1 battery
// report inside a 1.2 s query window (plus a session latch), so
// idle/detached-then-reattached controllers showed "not found"
// while being perfectly present. Battery now also arrives via
// the listener thread atomics; a short A1 collect runs only when
// battery is still unknown.
static void GpSyncBatteryFromListener() {
    LONG l = g_gpBatLAtomic, r = g_gpBatRAtomic;
    if (l >= 1 && l <= 100) g_gp.batL = (int)l;
    if (r >= 1 && r <= 100) g_gp.batR = (int)r;
}
static bool GpQueryStatus() {
    // Holds g_hidLock: g_hid is used directly here, and the
    // self-check thread may write the saved sleep meanwhile.
    AcquireSRWLockExclusive(&g_hidLock);
    auto ifaces = HidEnumerate(true);
    g_gp.hidPresent = !ifaces.empty();
    g_gp.present = g_gp.hidPresent;
    GpSyncBatteryFromListener();
    if (!g_gp.hidPresent) {
        HidCloseLocked();
        Log("gamepad status: vendor HID interface not enumerated (detached or keyboard/mouse mode without vendor interface)");
        ReleaseSRWLockExclusive(&g_hidLock);
        return false;
    }
    if (g_hid == INVALID_HANDLE_VALUE) HidOpen();
    if (g_gp.batL < 0 && g_hid != INVALID_HANDLE_VALUE) {
        bool gotA1 = false;
        GpStatusAttempt(g_hid, 0, "baseline-a1", 500, &gotA1);
        GpSyncBatteryFromListener();
        Log("gamepad status: HID present, A1 collect gotA1=%d batL=%d batR=%d",
            gotA1 ? 1 : 0, g_gp.batL, g_gp.batR);
    } else {
        Log("gamepad status: HID present batL=%d batR=%d",
            g_gp.batL, g_gp.batR);
    }
    ReleaseSRWLockExclusive(&g_hidLock);
    return true;
}
static void RemapSyncLabels();
static void LegionSyncLabels();
static void CalSyncUi(); // v1.9.8
static void CalOnControllersDetached(); // v1.9.8
static void GpSyncUi() {
    if (!g_hGpInfo) return;
    GpSyncBatteryFromListener();
    wchar_t b[192];
    bool batKnown = g_gp.batL >= 0 && g_gp.batR >= 0;
    if (g_gp.mode == 2 && batKnown)
        swprintf(b, 192, T(L"Контроллеры подключены · батарея L %d%% / R %d%% · режим клавиатуры/мыши"),
                 g_gp.batL, g_gp.batR);
    else if (g_gp.mode == 2)
        swprintf(b, 192, T(L"Контроллеры подключены · режим клавиатуры/мыши (стик-навигация недоступна)"));
    else if (g_gp.mode == 3)
        swprintf(b, 192, T(L"Контроллеры видны как XInput, HID-интерфейс недоступен"));
    else if (g_gp.present && g_gp.fw[0] && batKnown)
        swprintf(b, 192, T(L"Контроллеры подключены · батарея L %d%% / R %d%% · прошивка %hs"),
                 g_gp.batL, g_gp.batR, g_gp.fw);
    else if (g_gp.present && batKnown)
        swprintf(b, 192, T(L"Контроллеры подключены (HID) · батарея L %d%% / R %d%%"),
                 g_gp.batL, g_gp.batR);
    else if (g_gp.present)
        swprintf(b, 192, T(L"Контроллеры подключены (HID)"));
    else
        swprintf(b, 192, T(L"Контроллеры не найдены (HID) — настройки применятся при подключении"));
    SetWindowTextW(g_hGpInfo, b);
    if (g_hGpLight) SendMessageW(g_hGpLight, BM_SETCHECK,
                                 g_gp.light ? BST_CHECKED : BST_UNCHECKED, 0);
    if (g_hGpTouch) SendMessageW(g_hGpTouch, BM_SETCHECK,
                                 g_gp.touch ? BST_CHECKED : BST_UNCHECKED, 0);
    if (g_hGpBright) SendMessageW(g_hGpBright, TBM_SETPOS, TRUE, g_gp.bright);
    if (g_hGpBrightVal) {
        swprintf(b, 160, L"%d%%", g_gp.bright);
        SetWindowTextW(g_hGpBrightVal, b);
    }
    for (auto h : g_hGpVib) if (h) InvalidateRect(h, nullptr, TRUE);
    for (auto h : g_hGpColor) if (h) InvalidateRect(h, nullptr, TRUE);
    for (auto h : g_hGpLMode) if (h) InvalidateRect(h, nullptr, TRUE);
    for (auto h : g_hGpTpVib) if (h) InvalidateRect(h, nullptr, TRUE);
    for (auto h : g_hGpSleep) if (h) InvalidateRect(h, nullptr, TRUE);
    RemapSyncLabels();
    LegionSyncLabels();
    if (g_hGpDzL) SendMessageW(g_hGpDzL, TBM_SETPOS, TRUE, g_gp.dzL);
    if (g_hGpDzR) SendMessageW(g_hGpDzR, TBM_SETPOS, TRUE, g_gp.dzR);
    if (g_hGpDzLVal) { swprintf(b, 160, L"%d%%", g_gp.dzL);
                       SetWindowTextW(g_hGpDzLVal, b); }
    if (g_hGpDzRVal) { swprintf(b, 160, L"%d%%", g_gp.dzR);
                       SetWindowTextW(g_hGpDzRVal, b); }
    CalSyncUi(); // v1.9.8: dynamic labels survive relabel/refresh
    StickCursorSyncUi(); // v2.6.3
}
static void GpPresencePoll(const char* why);
static void GpReapplyVibration(const char* why); // v2.4.6
static bool GpApplySavedSleep(const char* why, bool force = false);
static void RefreshGamepadSection() {
    GpQueryStatus();
    GpPresencePoll("refresh");
    GpSyncUi();
}
// v1.8.5: periodic/device-change presence poll. Detach, reattach
// and the controller gamepad<->keyboard/mouse mode switch all
// surface here without restarting the program. Mode: HID+XInput
// = gamepad; HID without XInput = keyboard/mouse (FPS) mode --
// panel stays fully usable by touch/mouse, stick nav just stops;
// XInput without HID = vendor interface gone (commands fail
// soft); neither = detached.
static void GpPresencePoll(const char* why) {
    bool hid = !HidEnumerate(true).empty();
    bool xi = NavXInputConnected();
    int mode = (hid && xi) ? 1 : hid ? 2 : xi ? 3 : 0;
    int oldBatL = g_gp.batL, oldBatR = g_gp.batR;
    GpSyncBatteryFromListener();
    bool changed = hid != g_gp.hidPresent || xi != g_gp.xinputPresent ||
                   mode != g_gp.mode || g_gp.batL != oldBatL ||
                   g_gp.batR != oldBatR;
    if (!changed) return;
    Log("gamepad presence (%s): hid=%d xinput=%d mode=%d batL=%d batR=%d",
        why, hid ? 1 : 0, xi ? 1 : 0, mode, g_gp.batL, g_gp.batR);
    bool reconnected = hid && !g_gp.hidPresent;
    g_gp.hidPresent = hid;
    g_gp.xinputPresent = xi;
    g_gp.mode = mode;
    g_gp.present = hid;
    if (!hid) { HidClose(); CalOnControllersDetached(); } // v1.9.8
    GpSyncUi();
    // v2.4.6: firmware can drop vibration settings across a
    // detach/sleep cycle and there is no reliable readback, so
    // re-write the saved level/touchpad vibration once per
    // reconnect event (never on a timer).
    if (reconnected) {
        GpReapplyVibration(why);
        // Firmware drops the sleep setting across detach/sleep:
        // re-write the saved value once per reconnect event.
        GpApplySavedSleep("reconnect", true);
    }
}
static bool GpBoth(const BYTE* tmpl, int len, int ctrlPos, const char* what) {
    BYTE cmd[16]; memcpy(cmd, tmpl, len);
    cmd[ctrlPos] = 0x03;
    bool ok = HidWrite(cmd, len, what);
    Sleep(50);
    cmd[ctrlPos] = 0x04;
    ok = HidWrite(cmd, len, what) && ok;
    return ok;
}
static bool GpWriteVibLevel(int level, const char* what) {
    BYTE cmd[] = {0x06, 0x67, 0x02, 0x03, (BYTE)level, 0x01};
    return GpBoth(cmd, 6, 3, what);
}
static bool GpWriteTpVib(int level, const char* what) {
    BYTE cmd[] = {0x00, 0x06, 0x06, 0x00, (BYTE)level};
    return HidWrite(cmd, 5, what);
}
// v2.4.6: re-write saved vibration settings (level,
// touchpad) after a controller reconnect; firmware may have
// reset them and no readback exists to check. The firmware
// vibration mode is never written any more (v2.9.0 removal).
static void GpReapplyVibration(const char* why) {
    if (!g_startupVibration) {
        Log("vibration reapply (%s) skipped: startup vibration off in Advanced", why);
        return;
    }
    bool ok1 = GpWriteVibLevel(g_gp.vib, "vibration-level-reapply");
    Sleep(50);
    bool ok3 = GpWriteTpVib(g_gp.tpVib, "touchpad-vibration-reapply");
    Log("vibration reapply (%s): level=%d ok=%d tpvib=%d ok=%d",
        why, g_gp.vib, ok1 ? 1 : 0, g_gp.tpVib, ok3 ? 1 : 0);
}

// v2.9.0 vibration preview: choosing a vibration level plays
// one fixed XInput pattern, so the level can be felt
// immediately without a game. Firmware vibration modes
// (FPS/Racing/AVG/SPG/RPG) were removed by the user's
// decision 2026-12-31: in preview they felt identical, only
// the level (off/weak/medium/strong) differs. Pattern:
// left motor alone 5/10/20/35%, right motor alone
// 5/10/20/35%, then both at 50% as a reference. ~1.92 s
// total, driven by panel timer 16 so the UI thread never
// blocks. Motors are always stopped at the end, on restart,
// on panel hide (WM_SHOWWINDOW) and on quit.
struct XI_VIBRATION { WORD wLeftMotorSpeed; WORD wRightMotorSpeed; };
typedef DWORD (WINAPI *PFN_XInputSetState)(DWORD, XI_VIBRATION*);
static PFN_XInputSetState pXInputSetState = nullptr;
static bool g_vibPrevInit = false, g_vibPrevActive = false;
static int g_vibPrevStep = 0, g_vibPrevLevel = 0;
static const struct { int left; int right; int ms; }
kVibPrevPattern[] = {
    {5, 0, 140}, {0, 0, 60}, {10, 0, 140}, {0, 0, 60},
    {20, 0, 140}, {0, 0, 60}, {35, 0, 160}, {0, 0, 90},
    {0, 5, 140}, {0, 0, 60}, {0, 10, 140}, {0, 0, 60},
    {0, 20, 140}, {0, 0, 60}, {0, 35, 160}, {0, 0, 90},
    {50, 50, 220},
};
static const int kVibPrevSteps =
    (int)(sizeof(kVibPrevPattern) / sizeof(kVibPrevPattern[0]));
static bool VibPreviewLoad() {
    if (g_vibPrevInit) return pXInputSetState != nullptr;
    g_vibPrevInit = true;
    const wchar_t* dlls[] = {L"xinput1_4.dll", L"xinput1_3.dll",
                             L"xinput9_1_0.dll"};
    for (auto d : dlls) {
        HMODULE m = LoadLibraryW(d);
        if (!m) continue;
        pXInputSetState = (PFN_XInputSetState)
            GetProcAddress(m, "XInputSetState");
        if (pXInputSetState) {
            Log("vibration preview: XInput loaded %s",
                ToUtf8(d).c_str());
            return true;
        }
    }
    Log("vibration preview: XInput not available");
    return false;
}
static DWORD VibPreviewSet(int leftPct, int rightPct) {
    if (!VibPreviewLoad()) return ERROR_DLL_NOT_FOUND;
    XI_VIBRATION v{};
    v.wLeftMotorSpeed = (WORD)(65535 * leftPct / 100);
    v.wRightMotorSpeed = (WORD)(65535 * rightPct / 100);
    return pXInputSetState(0, &v);
}
static void VibPreviewStop(const char* why) {
    if (g_hwnd) KillTimer(g_hwnd, 16);
    if (!g_vibPrevActive) return;
    g_vibPrevActive = false;
    DWORD err = VibPreviewSet(0, 0);
    Log("vibration preview stop (%s): level=%d "
        "XInputSetState(0) err=%lu", why, g_vibPrevLevel,
        (unsigned long)err);
}
static bool VibPreviewStart(const char* why) {
    VibPreviewStop("restart"); // never stack two patterns
    g_vibPrevLevel = g_gp.vib;
    if (g_vibPrevLevel <= 0) {
        Log("vibration preview skipped (%s): level=off", why);
        return false;
    }
    DWORD err = VibPreviewSet(kVibPrevPattern[0].left,
                              kVibPrevPattern[0].right);
    Log("vibration preview start (%s): level=%d "
        "step=0 left=%d right=%d XInputSetState err=%lu", why,
        g_vibPrevLevel, kVibPrevPattern[0].left,
        kVibPrevPattern[0].right, (unsigned long)err);
    if (err != ERROR_SUCCESS) {
        VibPreviewSet(0, 0); // best effort: never leave motors on
        return false;
    }
    g_vibPrevActive = true;
    g_vibPrevStep = 0;
    if (g_hwnd) SetTimer(g_hwnd, 16, kVibPrevPattern[0].ms,
                         nullptr);
    return true;
}
static void VibPreviewTick() {
    if (!g_vibPrevActive) return;
    g_vibPrevStep++;
    if (g_vibPrevStep >= kVibPrevSteps) {
        VibPreviewStop("pattern done");
        return;
    }
    int left = kVibPrevPattern[g_vibPrevStep].left;
    int right = kVibPrevPattern[g_vibPrevStep].right;
    DWORD err = VibPreviewSet(left, right);
    Log("vibration preview step=%d left=%d right=%d level=%d "
        "XInputSetState err=%lu", g_vibPrevStep, left,
        right, g_vibPrevLevel, (unsigned long)err);
    if (err != ERROR_SUCCESS) {
        VibPreviewStop("XInput error");
        SetStatus(T(L"Предпросмотр вибрации недоступен — XInput не отвечает"));
        return;
    }
    if (g_hwnd) SetTimer(g_hwnd, 16,
                         kVibPrevPattern[g_vibPrevStep].ms,
                         nullptr);
}

static bool GpApplyVib(int level, bool preview = true) {
    if (g_suppressVibApply) {
        g_gp.vib = level;
        Log("vibration apply suppressed at startup level=%d (startup vibration off)", level);
        GpSaveIni(); GpSyncUi();
        return true;
    }
    g_gp.vib = level;
    if (level <= 0) VibPreviewStop("vibration off");
    bool ok = GpWriteVibLevel(level, "vibration-level");
    if (ok) { // confirm pass: no readback, write once more (v2.4.6)
        Sleep(100);
        ok = GpWriteVibLevel(level, "vibration-level-confirm") && ok;
    }
    GpSaveIni(); GpSyncUi();
    if (!ok) {
        SetStatus(T(L"Геймпад не найден — вибрация не применена"));
    } else if (preview && level > 0) {
        SetStatus(VibPreviewStart("level")
            ? T(L"Вибрация применена — предпросмотр вибрации")
            : T(L"Предпросмотр вибрации недоступен — XInput не отвечает"));
    } else {
        SetStatus(T(L"Вибрация геймпада применена"));
    }
    return ok;
}
static bool GpApplyLightProfile() {
    BYTE cmd[] = {0x0C, 0x72, 0x01, 0x03, (BYTE)g_gp.lmode,
                  (BYTE)g_gp.r, (BYTE)g_gp.g, (BYTE)g_gp.b,
                  (BYTE)g_gp.bright, (BYTE)(100 - g_gp.speed), 0x03, 0x01};
    bool ok = GpBoth(cmd, 12, 3, "light-profile");
    Sleep(50);
    BYTE load[] = {0x06, 0x73, 0x02, 0x03, 0x03, 0x01};
    ok = GpBoth(load, 6, 3, "light-load") && ok;
    GpSaveIni(); GpSyncUi();
    SetStatus(ok ? T(L"Подсветка стиков применена")
                 : T(L"Геймпад не найден — подсветка не применена"));
    return ok;
}
static bool GpApplyLightOn(bool on) {
    g_gp.light = on;
    BYTE cmd[] = {0x06, 0x70, 0x02, 0x03, (BYTE)(on ? 1 : 0), 0x01};
    bool ok = GpBoth(cmd, 6, 3, "light-onoff");
    if (ok && on) { Sleep(50); return GpApplyLightProfile(); }
    GpSaveIni(); GpSyncUi();
    SetStatus(ok ? (on ? T(L"Подсветка стиков включена") : T(L"Подсветка стиков выключена"))
                 : T(L"Геймпад не найден — подсветка не применена"));
    return ok;
}
static bool GpApplyTouch(bool on) {
    g_gp.touch = on;
    BYTE cmd[] = {0x06, 0x6B, 0x02, 0x04, (BYTE)(on ? 1 : 0), 0x01};
    bool ok = HidWrite(cmd, 6, "touchpad-onoff");
    GpSaveIni(); GpSyncUi();
    SetStatus(ok ? (on ? T(L"Тачпад включён") : T(L"Тачпад выключен"))
                 : T(L"Геймпад не найден — тачпад не изменён"));
    return ok;
}
// Test: controller sleep timer. Command proven by two open
// projects for this device family (GoTweaks SetSleepTimer and
// LLG_Dev_scripts legion_configurator create_sleep_time_command):
// 05 06 33 01 [ctrl 03/04] [minutes] 01, range 0..60,
// 0 = never sleep. HidWrite adds the 0x05 report id, so the
// data here starts at the length byte, like vibration/light.
// No readback of the current value exists in either project
// or in the B0 status report this program parses, so the UI
// highlights the value saved in ini and only after a
// successful write to both controllers; the console test
// (idle past the chosen time / never) is the proof.
static const int GP_SLEEP_VALUES[6] = {5, 10, 15, 30, 60, 0};
// Write one sleep value to both controllers + confirm pass.
// No status, no ini: callers decide. Safe from the UI and
// self-check threads (HidWrite serializes g_hid).
static bool GpWriteSleep(int minutes, const char* why) {
    if (minutes < 0 || minutes > 60) {
        Log("controller sleep apply %s minutes=%d ok=0 invalid, not written",
            why, minutes);
        return false;
    }
    BYTE cmd[] = {0x06, 0x33, 0x01, 0x03, (BYTE)minutes, 0x01};
    bool ok = GpBoth(cmd, 6, 3, "controller-sleep");
    if (ok) { // confirm pass, no readback (like vibration)
        Sleep(100);
        ok = GpBoth(cmd, 6, 3, "controller-sleep-confirm") && ok;
    }
    Log("controller sleep apply %s minutes=%d ok=%d cmd=05 06 33 01 [03/04] %02X 01 readback=none",
        why, minutes, ok ? 1 : 0, minutes);
    if (ok)
        InterlockedExchange(&g_gpSleepLastOkTick, (LONG)GetTickCount());
    return ok;
}
// Re-apply the value saved in ini (sleep_min). The firmware
// does not keep it across a long idle / sleep / reconnect
// (proven 2027-01-01: "never" written ok, pads asleep hours
// later), so this runs at startup, on wake/reconnect, in
// the self-check and periodically while reports flow --
// never on a per-second timer, never touching ini or the
// status line. A sleeping pad cannot be woken by this
// command; the first button press wakes it, the listener
// then posts the wake re-apply. force=false dedups a burst
// (startup + first HID open + self-check) within 15 s of a
// successful write; wake/reconnect/periodic pass force=true
// because the setting may have been reset by that very
// sleep, however recent the previous write was.
static bool GpApplySavedSleep(const char* why, bool force) {
    int minutes = (int)g_gpSleepMinAtomic;
    if (minutes < 0) {
        Log("controller sleep apply %s skipped: no saved sleep_min",
            why);
        return false;
    }
    if (!force) {
        DWORD last = (DWORD)g_gpSleepLastOkTick;
        DWORD now = GetTickCount();
        if (last && now - last < 15000) {
            Log("controller sleep apply %s minutes=%d ok=1 skipped=recent-success ageMs=%lu",
                why, minutes, now - last);
            return true;
        }
    }
    return GpWriteSleep(minutes, why);
}
// Listener thread -> UI thread wake/reconnect re-apply.
// Deduped by the pending flag: one post per transition,
// however many reports arrive while it is queued.
static void GpSleepPostReapply(int reason) { // 1 reopen, 2 wake
    if (g_gpSleepMinAtomic < 0) return; // nothing saved to apply
    if (InterlockedCompareExchange(&g_gpSleepReapplyPending, 1, 0) != 0)
        return;
    if (!g_hwnd ||
        !PostMessageW(g_hwnd, WM_APP_SLEEP_REAPPLY, (WPARAM)reason, 0)) {
        InterlockedExchange(&g_gpSleepReapplyPending, 0);
        Log("controller sleep reapply post failed reason=%d", reason);
    }
}
// Periodic refresh, UI 1 s timer: only "never" (0), only
// while reports are actually flowing, at most once per
// 5 min, log only on the write itself. A finite saved
// timer is NOT refreshed: rewriting it while the pads
// idle-but-report could keep resetting its countdown and
// the pads would never sleep. If the startup write failed
// (pads asleep), this also retries once reports flow,
// at most once a minute.
static void GpSleepPeriodicTick() {
    if (g_gpSleepMinAtomic != 0 || !g_legionHidOpen || g_quitting)
        return;
    DWORD now = GetTickCount();
    DWORD lastRep = (DWORD)g_legionLastReportTick;
    if (!lastRep || now - lastRep > 10000) return; // not flowing
    DWORD lastOk = (DWORD)g_gpSleepLastOkTick;
    if (lastOk && now - lastOk < 5 * 60 * 1000) return;
    static DWORD lastAttempt = 0;
    if (lastAttempt && now - lastAttempt < 60000) return;
    lastAttempt = now;
    GpApplySavedSleep("periodic", true);
}
static bool GpApplySleep(int minutes) { // manual button
    bool valid = false;
    for (int v : GP_SLEEP_VALUES) if (v == minutes) valid = true;
    if (!valid) {
        Log("controller sleep: invalid minutes=%d, not written",
            minutes);
        return false;
    }
    bool ok = GpWriteSleep(minutes, "manual");
    if (!ok) {
        SetStatus(T(L"Геймпад не найден — сон контроллеров не изменён"));
        return false;
    }
    g_gp.sleepMin = minutes;
    InterlockedExchange(&g_gpSleepMinAtomic, minutes);
    GpSaveIni(); GpSyncUi();
    if (minutes == 0)
        SetStatus(T(L"Сон контроллеров отключён (не уходить в сон)"));
    else {
        wchar_t b[160];
        swprintf(b, 160, T(L"Сон контроллеров: %d мин бездействия"),
                 minutes);
        SetStatus(b);
    }
    return true;
}
static bool GpApplyTpVib(int level) {
    g_gp.tpVib = level;
    bool ok = GpWriteTpVib(level, "touchpad-vibration");
    if (ok) {
        Sleep(100);
        ok = GpWriteTpVib(level, "touchpad-vibration-confirm") && ok;
    }
    GpSaveIni(); GpSyncUi();
    SetStatus(ok ? T(L"Вибрация тачпада применена")
                 : T(L"Геймпад не найден — вибрация тачпада не применена"));
    return ok;
}


// ---- macros (v1.9.2) ----
// 4 macro slots: recorded keyboard/mouse sequences with delays,
// like Legion Space key combinations but as full sequences.
// Assignable to Y1/Y2/Y3/M2/M3 (remap list) and Legion L/R
// short/long. v2.2.0: extra-button presses are read directly
// from the vendor report stream (byte 20 bits, GyroDiag v0.2
// log on the device) by the Legion listener; the old F13..F17
// firmware mapping never applied on the tested device
// (Y1->Esc/F13 writes returned ok but did nothing), so it is
// gone. Recording uses low-level hooks, installed only while
// recording; injected input is always ignored (no loops).
struct MacroStep {
    int delayMs = 0; // delay before this step
    int type = 0;    // 0=key, 1=mouse button, 2=wheel, 3=window cycle (v2.3.1)
    int code = 0;    // vk / mouse btn 0=L 1=R 2=M 3=X1 4=X2
    int scan = 0;    // key scan code
    bool down = true;
    int data = 0;    // wheel delta / window cycle dir +1/-1
};
static const int MACRO_COUNT = 4, MACRO_MAX_STEPS = 32;
static std::vector<MacroStep> g_macros[MACRO_COUNT];
static int g_macroSel = 0;
static bool g_macroRecording = false;
static DWORD g_macroRecStart = 0, g_macroRecLast = 0;
static std::vector<MacroStep> g_macroRecBackup;
static volatile LONG g_macroPlaying = 0;
static HHOOK g_macroKbHook = nullptr, g_macroMouseHook = nullptr;
static bool g_macroRecKeyDown[256] = {}; // v2.2.0 autorepeat filter
static bool g_macroRecMouseDown[5] = {};
// v2.9.0 hold-repeat, per macro slot. Old ini without the keys
// loads repeat off (behaviour exactly as before).
static bool g_macroRepeat[MACRO_COUNT] = {};
static int g_macroRepeatMs[MACRO_COUNT] = {200, 200, 200, 200};
// Test: macro mode per slot. 0 normal press-release,
// 1 repeat while held, 2 hold key while held (push-to-talk).
static int g_macroMode[MACRO_COUNT] = {};
static volatile LONG g_macroHoldReleaseGen = 0;
static volatile LONG g_macroHoldReleaseReason = 0; // 1 panel 2 mode 3 quit 4 clear/record
static void MacroHoldReleaseAll(int reason, const char* why) {
    InterlockedExchange(&g_macroHoldReleaseReason, reason);
    InterlockedIncrement(&g_macroHoldReleaseGen);
    Log("macro hold release requested reason=%d (%s)", reason, why);
}
static const int MACRO_REPEAT_MIN_MS = 50, MACRO_REPEAT_MAX_MS = 1000;
static const DWORD MACRO_REPEAT_INITIAL_MS = 300;
// Latest Y1..M3 bits from the HID listener (defined here so
// the macro thread can poll hold state; listener updates it).
static volatile LONG g_extraBitsAtomic = 0;

static void MacroSaveIni() {
    std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
    for (int i = 0; i < MACRO_COUNT; i++) {
        std::string v;
        for (auto& st : g_macros[i]) {
            char b[64];
            if (st.type == 0)
                snprintf(b, sizeof(b), "%d,0,%d,%d,%d;", st.delayMs,
                         st.code, st.scan, st.down ? 1 : 0);
            else if (st.type == 1)
                snprintf(b, sizeof(b), "%d,1,%d,%d;", st.delayMs,
                         st.code, st.down ? 1 : 0);
            else if (st.type == 3)
                snprintf(b, sizeof(b), "%d,3,%d;", st.delayMs, st.data);
            else
                snprintf(b, sizeof(b), "%d,2,%d;", st.delayMs, st.data);
            v += b;
        }
        char key[16]; snprintf(key, sizeof(key), "macro%d", i + 1);
        WritePrivateProfileStringA("macros", key, v.c_str(),
                                   ToUtf8(ini.c_str()).c_str());
        char rk[24], ik[24];
        snprintf(rk, sizeof(rk), "macro%d_repeat", i + 1);
        snprintf(ik, sizeof(ik), "macro%d_repeat_ms", i + 1);
        IniSetInt("macros", rk, g_macroMode[i] == 1 ? 1 : 0);
        IniSetInt("macros", ik, g_macroRepeatMs[i]);
        char mk[24]; snprintf(mk, sizeof(mk), "macro%d_mode", i + 1);
        IniSetInt("macros", mk, g_macroMode[i]);
    }
}
static void MacroLoadIni() {
    std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
    for (int i = 0; i < MACRO_COUNT; i++) {
        char key[16]; snprintf(key, sizeof(key), "macro%d", i + 1);
        char buf[4096] = {};
        GetPrivateProfileStringA("macros", key, "", buf, sizeof(buf),
                                 ToUtf8(ini.c_str()).c_str());
        g_macros[i].clear();
        char* save = nullptr;
        for (char* tok = strtok_s(buf, ";", &save); tok;
             tok = strtok_s(nullptr, ";", &save)) {
            int d = 0, t = -1, a = 0, b = 0, c = 0;
            int n = sscanf(tok, "%d,%d,%d,%d,%d", &d, &t, &a, &b, &c);
            if (n < 3 || (int)g_macros[i].size() >= MACRO_MAX_STEPS)
                continue;
            MacroStep st; st.delayMs = d < 0 ? 0 : (d > 5000 ? 5000 : d);
            st.type = t;
            if (t == 0 && n >= 5) { st.code = a; st.scan = b; st.down = c != 0; }
            else if (t == 1 && n >= 4) { st.code = a; st.down = b != 0; }
            else if (t == 2 || t == 3) { st.data = a; }
            else continue;
            g_macros[i].push_back(st);
        }
        char rk[24], ik[24];
        snprintf(rk, sizeof(rk), "macro%d_repeat", i + 1);
        snprintf(ik, sizeof(ik), "macro%d_repeat_ms", i + 1);
        g_macroRepeat[i] = IniGetInt("macros", rk, 0) != 0;
        {
            char mk[24]; snprintf(mk, sizeof(mk), "macro%d_mode", i + 1);
            // Old ini has no mode key: migrate from repeat flag,
            // behaviour unchanged. -1 sentinel = key absent.
            int mode = IniGetInt("macros", mk, -1);
            if (mode < 0 || mode > 2)
                mode = g_macroRepeat[i] ? 1 : 0;
            g_macroMode[i] = mode;
            g_macroRepeat[i] = mode == 1;
        }
        int ms = IniGetInt("macros", ik, 200);
        ms = ((ms + 25) / 50) * 50; // snap to slider step
        if (ms < MACRO_REPEAT_MIN_MS) ms = MACRO_REPEAT_MIN_MS;
        if (ms > MACRO_REPEAT_MAX_MS) ms = MACRO_REPEAT_MAX_MS;
        g_macroRepeatMs[i] = ms;
        Log("macro %d loaded: %d steps mode=%d repeat=%d repeat_ms=%d",
            i + 1, (int)g_macros[i].size(), g_macroMode[i],
            g_macroRepeat[i] ? 1 : 0, g_macroRepeatMs[i]);
    }
}
static std::wstring MacroKeyName(int vk, int scan) {
    switch (vk) {
        case VK_CONTROL: case VK_LCONTROL: return L"Ctrl";
        case VK_RCONTROL: return L"RCtrl";
        case VK_SHIFT: case VK_LSHIFT: return L"Shift";
        case VK_RSHIFT: return L"RShift";
        case VK_MENU: case VK_LMENU: return L"Alt";
        case VK_RMENU: return L"RAlt";
        case VK_LWIN: case VK_RWIN: return L"Win";
        case VK_SPACE: return L"Space";
        case VK_RETURN: return L"Enter";
        case VK_ESCAPE: return L"Esc";
        case VK_TAB: return L"Tab";
    }
    wchar_t name[64] = {};
    LONG l = (LONG)(scan << 16);
    if (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN ||
        vk == VK_HOME || vk == VK_END || vk == VK_PRIOR || vk == VK_NEXT ||
        vk == VK_INSERT || vk == VK_DELETE || vk == VK_RMENU ||
        vk == VK_RCONTROL)
        l |= (1 << 24);
    if (scan && GetKeyNameTextW(l, name, 64) > 0) return name;
    swprintf(name, 64, L"VK%02X", vk);
    return name;
}
static std::wstring MacroStepsText(int idx) {
    if (g_macros[idx].empty()) return T(L"пустой");
    std::wstring out;
    const wchar_t* mb[5] = {L"ЛКМ", L"ПКМ", L"СКМ", L"X1", L"X2"};
    for (auto& st : g_macros[idx]) {
        if (!out.empty()) out += L" · ";
        if (st.delayMs >= 150) {
            wchar_t d[24]; swprintf(d, 24, L"%dms ", st.delayMs);
            out += d;
        }
        if (st.type == 0)
            out += MacroKeyName(st.code, st.scan) + (st.down ? L"↓" : L"↑");
        else if (st.type == 1)
            out += std::wstring(T(mb[st.code < 0 || st.code > 4 ? 0 : st.code])) +
                   (st.down ? L"↓" : L"↑");
        else if (st.type == 3) {
            out += T(st.data < 0 ? L"Предыдущее окно" : L"Следующее окно");
        } else {
            wchar_t d[32];
            swprintf(d, 32, L"%s %s", T(L"колесо"), st.data > 0 ? L"↑" : L"↓");
            out += d;
        }
    }
    return out;
}
static void MacroSyncUi() {
    if (g_hMacroName) {
        wchar_t b[32]; swprintf(b, 32, T(L"Макрос %d"), g_macroSel + 1);
        SetWindowTextW(g_hMacroName, b);
    }
    if (g_hMacroSteps)
        SetWindowTextW(g_hMacroSteps, MacroStepsText(g_macroSel).c_str());
    if (g_hMacroRecord)
        SetWindowTextW(g_hMacroRecord,
                       T(g_macroRecording ? L"Стоп" : L"Записать"));
    for (int i = 0; i < 3; i++)
        if (g_hMacroMode[i]) InvalidateRect(g_hMacroMode[i], nullptr, TRUE);
    if (g_hMacroRepeatMs)
        SendMessageW(g_hMacroRepeatMs, TBM_SETPOS, TRUE,
                     g_macroRepeatMs[g_macroSel]);
    if (g_hMacroRepeatVal) {
        wchar_t b[24];
        swprintf(b, 24, T(L"%d мс"), g_macroRepeatMs[g_macroSel]);
        SetWindowTextW(g_hMacroRepeatVal, b);
    }
    // Interval only matters with repeat on; keep it visible but
    // disabled otherwise so the state reads honestly.
    if (g_hMacroRepeatMs)
        EnableWindow(g_hMacroRepeatMs, g_macroMode[g_macroSel] == 1);
}
// holdKind: 0 = no physical hold source (test button, presets,
// Legion short press on release) -> always a single pass.
// 1 = extra button Y1..M3 (holdBtn 0..4, HID bits),
// 2 = Legion L/R long press (holdBtn 0/1, listener state).
struct MacroPlayCtx {
    int idx; std::vector<MacroStep> steps;
    int mode = 0; // 0 normal, 1 repeat, 2 hold key
    bool repeat = false; int repeatMs = 200;
    int holdKind = 0; int holdBtn = -1;
    DWORD pressTick = 0;
};
static bool MacroHoldStillDown(const MacroPlayCtx* ctx) {
    if (ctx->holdKind == 1) {
        static const BYTE bits[5] = {0x80, 0x40, 0x20, 0x08, 0x04};
        if (ctx->holdBtn < 0 || ctx->holdBtn > 4) return false;
        return ((BYTE)g_extraBitsAtomic & bits[ctx->holdBtn]) != 0;
    }
    if (ctx->holdKind == 2) {
        if (ctx->holdBtn < 0 || ctx->holdBtn > 1) return false;
        return (g_legionBtnAtomic & (1 << ctx->holdBtn)) != 0;
    }
    return false;
}
// One full pass. Anything left pressed is auto-released at the
// end of the pass, so repeats never overlap or stick.
static void MacroPlayPass(MacroPlayCtx* ctx, int pass) {
    Log("macro %d play start steps=%d pass=%d", ctx->idx + 1,
        (int)ctx->steps.size(), pass);
    std::vector<MacroStep> pressed;
    for (auto& st : ctx->steps) {
        if (st.delayMs > 0) Sleep(st.delayMs > 5000 ? 5000 : st.delayMs);
        INPUT in{}; bool send = true;
        if (st.type == 0) {
            in.type = INPUT_KEYBOARD;
            in.ki.wVk = (WORD)st.code;
            in.ki.wScan = (WORD)st.scan;
            in.ki.dwFlags = (st.scan ? KEYEVENTF_SCANCODE : 0) |
                            (st.down ? 0 : KEYEVENTF_KEYUP);
            if (st.code == VK_LEFT || st.code == VK_RIGHT ||
                st.code == VK_UP || st.code == VK_DOWN ||
                st.code == VK_HOME || st.code == VK_END ||
                st.code == VK_PRIOR || st.code == VK_NEXT ||
                st.code == VK_INSERT || st.code == VK_DELETE ||
                st.code == VK_RMENU || st.code == VK_RCONTROL ||
                st.code == VK_LWIN || st.code == VK_RWIN)
                in.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
            if (st.down) pressed.push_back(st);
            else for (int i = (int)pressed.size() - 1; i >= 0; i--)
                if (pressed[i].type == 0 && pressed[i].code == st.code) {
                    pressed.erase(pressed.begin() + i); break;
                }
        } else if (st.type == 1) {
            static const DWORD dn[5] = {MOUSEEVENTF_LEFTDOWN,
                MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_MIDDLEDOWN,
                MOUSEEVENTF_XDOWN, MOUSEEVENTF_XDOWN};
            static const DWORD up[5] = {MOUSEEVENTF_LEFTUP,
                MOUSEEVENTF_RIGHTUP, MOUSEEVENTF_MIDDLEUP,
                MOUSEEVENTF_XUP, MOUSEEVENTF_XUP};
            int b = st.code < 0 || st.code > 4 ? 0 : st.code;
            in.type = INPUT_MOUSE;
            in.mi.dwFlags = st.down ? dn[b] : up[b];
            if (b >= 3) in.mi.mouseData = (DWORD)(b - 2); // XBUTTON1/2
            if (st.down) pressed.push_back(st);
            else for (int i = (int)pressed.size() - 1; i >= 0; i--)
                if (pressed[i].type == 1 && pressed[i].code == st.code) {
                    pressed.erase(pressed.begin() + i); break;
                }
        } else if (st.type == 2) {
            in.type = INPUT_MOUSE;
            in.mi.dwFlags = MOUSEEVENTF_WHEEL;
            in.mi.mouseData = (DWORD)st.data;
        } else if (st.type == 3) {
            // Window cycling runs on the UI thread (panel hide +
            // foreground focus), macro thread only posts it.
            send = false;
            if (g_hwnd)
                PostMessageW(g_hwnd, WM_APP_WINDOW_CYCLE,
                             (WPARAM)(INT_PTR)(st.data < 0 ? -1 : 1), 0);
            Log("macro %d step window cycle dir=%d posted",
                ctx->idx + 1, st.data < 0 ? -1 : 1);
        } else send = false;
        if (send) {
            UINT sent = SendInput(1, &in, sizeof(INPUT));
            Log("macro %d step type=%d code=%d down=%d delay=%d sent=%u",
                ctx->idx + 1, st.type, st.code, st.down ? 1 : 0,
                st.delayMs, sent);
        }
    }
    // Release anything the macro left pressed (unbalanced macro).
    for (int i = (int)pressed.size() - 1; i >= 0; i--) {
        MacroStep st = pressed[i]; st.down = false; st.delayMs = 0;
        INPUT in{};
        if (st.type == 0) {
            in.type = INPUT_KEYBOARD;
            in.ki.wVk = (WORD)st.code; in.ki.wScan = (WORD)st.scan;
            in.ki.dwFlags = (st.scan ? KEYEVENTF_SCANCODE : 0) |
                            KEYEVENTF_KEYUP;
        } else {
            static const DWORD up[5] = {MOUSEEVENTF_LEFTUP,
                MOUSEEVENTF_RIGHTUP, MOUSEEVENTF_MIDDLEUP,
                MOUSEEVENTF_XUP, MOUSEEVENTF_XUP};
            int b = st.code < 0 || st.code > 4 ? 0 : st.code;
            in.type = INPUT_MOUSE; in.mi.dwFlags = up[b];
            if (b >= 3) in.mi.mouseData = (DWORD)(b - 2);
        }
        SendInput(1, &in, sizeof(INPUT));
        Log("macro %d auto-release type=%d code=%d", ctx->idx + 1,
            st.type, st.code);
    }
    Log("macro %d play done pass=%d", ctx->idx + 1, pass);
}
// Send one key/mouse step (hold mode). Wheel/window steps are
// not holdable and are skipped by the caller.
static void MacroSendStep(const MacroStep& st, int idx) {
    INPUT in{};
    if (st.type == 0) {
        in.type = INPUT_KEYBOARD;
        in.ki.wVk = (WORD)st.code;
        in.ki.wScan = (WORD)st.scan;
        in.ki.dwFlags = (st.scan ? KEYEVENTF_SCANCODE : 0) |
                        (st.down ? 0 : KEYEVENTF_KEYUP);
        if (st.code == VK_LEFT || st.code == VK_RIGHT ||
            st.code == VK_UP || st.code == VK_DOWN ||
            st.code == VK_HOME || st.code == VK_END ||
            st.code == VK_PRIOR || st.code == VK_NEXT ||
            st.code == VK_INSERT || st.code == VK_DELETE ||
            st.code == VK_RMENU || st.code == VK_RCONTROL ||
            st.code == VK_LWIN || st.code == VK_RWIN)
            in.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    } else if (st.type == 1) {
        static const DWORD dn[5] = {MOUSEEVENTF_LEFTDOWN,
            MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_MIDDLEDOWN,
            MOUSEEVENTF_XDOWN, MOUSEEVENTF_XDOWN};
        static const DWORD up[5] = {MOUSEEVENTF_LEFTUP,
            MOUSEEVENTF_RIGHTUP, MOUSEEVENTF_MIDDLEUP,
            MOUSEEVENTF_XUP, MOUSEEVENTF_XUP};
        int b = st.code < 0 || st.code > 4 ? 0 : st.code;
        in.type = INPUT_MOUSE;
        in.mi.dwFlags = st.down ? dn[b] : up[b];
        if (b >= 3) in.mi.mouseData = (DWORD)(b - 2);
    } else return;
    UINT sent = SendInput(1, &in, sizeof(INPUT));
    Log("macro %d hold step type=%d code=%d down=%d sent=%u",
        idx + 1, st.type, st.code, st.down ? 1 : 0, sent);
}
// Hold-key mode (push-to-talk): press every down-step of the
// macro once (the combination), keep it down while the extra
// button is held, release in reverse order on button release
// or any forced release (panel open, mode change, quit,
// clear/record). No repeats are synthesized.
static void MacroHoldPlay(MacroPlayCtx* ctx) {
    LONG gen = g_macroHoldReleaseGen;
    std::vector<MacroStep> pressed;
    Log("macro %d hold-key start kind=%d btn=%d steps=%d",
        ctx->idx + 1, ctx->holdKind, ctx->holdBtn,
        (int)ctx->steps.size());
    for (auto& st : ctx->steps) {
        if (!st.down || (st.type != 0 && st.type != 1)) continue;
        bool dup = false;
        for (auto& q : pressed)
            if (q.type == st.type && q.code == st.code) dup = true;
        if (dup) continue;
        if (st.delayMs > 0 && !pressed.empty())
            Sleep(st.delayMs > 1000 ? 1000 : st.delayMs);
        MacroSendStep(st, ctx->idx);
        pressed.push_back(st);
    }
    if (pressed.empty()) {
        Log("macro %d hold-key: no holdable steps, single pass",
            ctx->idx + 1);
        MacroPlayPass(ctx, 1);
        return;
    }
    const char* reason = "button released";
    while (MacroHoldStillDown(ctx)) {
        if (g_macroHoldReleaseGen != gen) {
            long r = g_macroHoldReleaseReason;
            reason = r == 1 ? "panel opened" :
                     r == 2 ? "mode changed" :
                     r == 3 ? "quit" : "clear/record";
            break;
        }
        Sleep(10);
    }
    for (int i = (int)pressed.size() - 1; i >= 0; i--) {
        MacroStep st = pressed[i]; st.down = false; st.delayMs = 0;
        MacroSendStep(st, ctx->idx);
    }
    Log("macro %d hold-key released reason=%s held_ms=%lu",
        ctx->idx + 1, reason,
        (unsigned long)(GetTickCount() - ctx->pressTick));
}
static DWORD WINAPI MacroPlayProc(LPVOID p) {
    MacroPlayCtx* ctx = (MacroPlayCtx*)p;
    if (ctx->mode == 2 && ctx->holdKind != 0) {
        MacroHoldPlay(ctx);
        InterlockedExchange(&g_macroPlaying, 0);
        delete ctx;
        return 0;
    }
    int pass = 1;
    if (ctx->repeat)
        Log("macro %d hold-repeat start kind=%d btn=%d interval=%dms",
            ctx->idx + 1, ctx->holdKind, ctx->holdBtn, ctx->repeatMs);
    for (;;) {
        MacroPlayPass(ctx, pass);
        if (!ctx->repeat) break;
        if (!MacroHoldStillDown(ctx)) {
            Log("macro %d hold-repeat stop: released passes=%d",
                ctx->idx + 1, pass);
            break;
        }
        // Next pass starts after the interval counted from the
        // end of this pass; the first repeat additionally waits
        // out the initial hold delay from the press, so a plain
        // tap never doubles. A long macro never overlaps itself.
        DWORD now = GetTickCount();
        DWORD earliest = now + (DWORD)ctx->repeatMs;
        if (pass == 1) {
            DWORD init = ctx->pressTick +
                (MACRO_REPEAT_INITIAL_MS > (DWORD)ctx->repeatMs
                     ? MACRO_REPEAT_INITIAL_MS : (DWORD)ctx->repeatMs);
            if ((LONG)(init - earliest) > 0) earliest = init;
        }
        bool released = false;
        while ((LONG)(earliest - GetTickCount()) > 0) {
            if (!MacroHoldStillDown(ctx)) { released = true; break; }
            Sleep(10);
        }
        if (released || !MacroHoldStillDown(ctx)) {
            Log("macro %d hold-repeat stop: released while waiting passes=%d",
                ctx->idx + 1, pass);
            break;
        }
        pass++;
        Log("macro %d hold-repeat pass=%d", ctx->idx + 1, pass);
    }
    InterlockedExchange(&g_macroPlaying, 0);
    delete ctx;
    return 0;
}
static void MacroPlay(int idx, const char* src,
                      int holdKind = 0, int holdBtn = -1) {
    if (idx < 0 || idx >= MACRO_COUNT) return;
    if (g_macroRecording) { Log("macro play blocked: recording"); return; }
    if (g_macros[idx].empty()) {
        Log("macro %d play skipped: empty (src=%s)", idx + 1, src);
        return;
    }
    if (InterlockedCompareExchange(&g_macroPlaying, 1, 0) != 0) {
        Log("macro %d play skipped: already playing", idx + 1);
        return;
    }
    wchar_t b[96];
    swprintf(b, 96, T(L"Играю макрос %d (%d шагов)"), idx + 1,
             (int)g_macros[idx].size());
    SetStatus(b);
    MacroPlayCtx* ctx = new MacroPlayCtx();
    ctx->idx = idx; ctx->steps = g_macros[idx];
    ctx->mode = g_macroMode[idx];
    ctx->repeat = ctx->mode == 1 && holdKind != 0;
    ctx->repeatMs = g_macroRepeatMs[idx];
    ctx->holdKind = holdKind; ctx->holdBtn = holdBtn;
    ctx->pressTick = GetTickCount();
    Log("macro %d play src=%s mode=%d repeat=%d interval=%d holdKind=%d holdBtn=%d",
        idx + 1, src, ctx->mode, ctx->repeat ? 1 : 0, ctx->repeatMs,
        holdKind, holdBtn);
    HANDLE th = CreateThread(nullptr, 0, MacroPlayProc, ctx, 0, nullptr);
    if (th) CloseHandle(th);
    else { InterlockedExchange(&g_macroPlaying, 0); delete ctx; }
}
static void MacroHookUpdate(); // fwd
static void MacroRecAdd(const MacroStep& st) {
    // v2.2.0: holding a key autorepeats keydown and used to fill
    // all 32 steps with repeats. Record one down per press.
    if (st.type == 0 && st.code >= 0 && st.code < 256) {
        if (st.down && g_macroRecKeyDown[st.code]) return;
        g_macroRecKeyDown[st.code] = st.down;
    }
    if (st.type == 1 && st.code >= 0 && st.code < 5) {
        if (st.down && g_macroRecMouseDown[st.code]) return;
        g_macroRecMouseDown[st.code] = st.down;
    }
    DWORD now = GetTickCount();
    if ((int)g_macros[g_macroSel].size() >= MACRO_MAX_STEPS ||
        now - g_macroRecStart > 10000) {
        if (g_hwnd) PostMessageW(g_hwnd, WM_APP_MACRO_REC_STOP, 0, 0);
        return;
    }
    MacroStep s = st;
    s.delayMs = g_macros[g_macroSel].empty()
                    ? 0 : (int)(now - g_macroRecLast);
    if (s.delayMs > 5000) s.delayMs = 5000;
    g_macroRecLast = now;
    g_macros[g_macroSel].push_back(s);
    Log("macro %d rec step %d type=%d code=%d down=%d delay=%d",
        g_macroSel + 1, (int)g_macros[g_macroSel].size(), s.type,
        s.code, s.down ? 1 : 0, s.delayMs);
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_MACRO_REC_STOP, 1, 0);
}
static LRESULT CALLBACK MacroKbHookProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION) {
        KBDLLHOOKSTRUCT* k = (KBDLLHOOKSTRUCT*)lp;
        // v2.8.0 point 5: the touch keyboard (TextInputHost)
        // sends keys as injected (LLKHF_INJECTED); filtering them
        // out made macro recording blind to it. While recording
        // we accept injected keys too; our own macro playback
        // never runs while recording, so no self-recording.
        if (true) {
            bool down = wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN;
            bool up = wp == WM_KEYUP || wp == WM_SYSKEYUP;
            if (g_macroRecording && (down || up)) {
                if (k->vkCode == VK_ESCAPE && down) {
                    if (g_hwnd) PostMessageW(g_hwnd,
                                             WM_APP_MACRO_REC_STOP, 0, 0);
                    return 1;
                }
                MacroStep st; st.type = 0; st.code = (int)k->vkCode;
                st.scan = (int)k->scanCode; st.down = down;
                MacroRecAdd(st);
                return 1; // swallow while recording
            }
        }
    }
    return CallNextHookEx(g_macroKbHook, code, wp, lp);
}
static LRESULT CALLBACK MacroMouseHookProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION && g_macroRecording) {
        MSLLHOOKSTRUCT* m = (MSLLHOOKSTRUCT*)lp;
        if (!(m->flags & LLMHF_INJECTED)) {
            // Clicks on the panel itself are UI, not macro steps.
            RECT rc{};
            bool onPanel = g_hwnd && GetWindowRect(g_hwnd, &rc) &&
                           PtInRect(&rc, m->pt) &&
                           IsWindowVisible(g_hwnd);
            int btn = -1; bool down = false; bool isBtn = true;
            switch (wp) {
                case WM_LBUTTONDOWN: btn = 0; down = true; break;
                case WM_LBUTTONUP: btn = 0; break;
                case WM_RBUTTONDOWN: btn = 1; down = true; break;
                case WM_RBUTTONUP: btn = 1; break;
                case WM_MBUTTONDOWN: btn = 2; down = true; break;
                case WM_MBUTTONUP: btn = 2; break;
                case WM_XBUTTONDOWN:
                    btn = HIWORD(m->mouseData) == XBUTTON1 ? 3 : 4;
                    down = true; break;
                case WM_XBUTTONUP:
                    btn = HIWORD(m->mouseData) == XBUTTON1 ? 3 : 4; break;
                default: isBtn = false; break;
            }
            if (isBtn && !onPanel) {
                MacroStep st; st.type = 1; st.code = btn; st.down = down;
                MacroRecAdd(st);
                return 1;
            }
            if (wp == WM_MOUSEWHEEL && !onPanel) {
                MacroStep st; st.type = 2;
                st.data = (short)HIWORD(m->mouseData);
                MacroRecAdd(st);
                return 1;
            }
        }
    }
    return CallNextHookEx(g_macroMouseHook, code, wp, lp);
}
static void MacroHooksInstall() {
    if (!g_macroKbHook) {
        g_macroKbHook = SetWindowsHookExW(WH_KEYBOARD_LL,
            MacroKbHookProc, GetModuleHandleW(nullptr), 0);
        Log("macro keyboard hook install ok=%d err=%lu",
            g_macroKbHook ? 1 : 0,
            g_macroKbHook ? 0 : GetLastError());
    }
    if (!g_macroMouseHook) {
        g_macroMouseHook = SetWindowsHookExW(WH_MOUSE_LL,
            MacroMouseHookProc, GetModuleHandleW(nullptr), 0);
        Log("macro mouse hook install ok=%d err=%lu",
            g_macroMouseHook ? 1 : 0,
            g_macroMouseHook ? 0 : GetLastError());
    }
}
static void MacroHooksRemove() {
    if (g_macroKbHook) { UnhookWindowsHookEx(g_macroKbHook);
                         g_macroKbHook = nullptr; }
    if (g_macroMouseHook) { UnhookWindowsHookEx(g_macroMouseHook);
                            g_macroMouseHook = nullptr; }
    Log("macro hooks removed");
}
static void MacroRecordStart() {
    if (g_macroRecording) return;
    MacroHoldReleaseAll(4, "macro record");
    g_macroRecBackup = g_macros[g_macroSel];
    g_macros[g_macroSel].clear();
    memset(g_macroRecKeyDown, 0, sizeof(g_macroRecKeyDown));
    memset(g_macroRecMouseDown, 0, sizeof(g_macroRecMouseDown));
    g_macroRecording = true;
    g_macroRecStart = g_macroRecLast = GetTickCount();
    MacroHooksInstall();
    if (g_hwnd) SetTimer(g_hwnd, 11, 500, nullptr);
    wchar_t b[256];
    swprintf(b, 256,
        T(L"Запись макроса %d: нажимай клавиши и мышь, Esc — стоп (до 32 шагов, 10 с). Клики по панели не записываются"),
        g_macroSel + 1);
    SetStatus(b);
    Log("macro %d recording started (touch keyboard injected keys accepted)", g_macroSel + 1);
    MacroSyncUi();
}
static void MacroRecordStop() {
    if (!g_macroRecording) return;
    g_macroRecording = false;
    if (g_hwnd) KillTimer(g_hwnd, 11);
    if (g_macros[g_macroSel].empty()) {
        g_macros[g_macroSel] = g_macroRecBackup;
        wchar_t b[128];
        swprintf(b, 128, T(L"Запись отменена — макрос %d без изменений"),
                 g_macroSel + 1);
        SetStatus(b);
        Log("macro %d recording cancelled (no steps)", g_macroSel + 1);
    } else {
        MacroSaveIni();
        wchar_t b[128];
        swprintf(b, 128, T(L"Макрос %d записан: %d шагов"),
                 g_macroSel + 1, (int)g_macros[g_macroSel].size());
        SetStatus(b);
        Log("macro %d recorded steps=%d", g_macroSel + 1,
            (int)g_macros[g_macroSel].size());
    }
    MacroSyncUi();
    MacroHookUpdate();
}
static void MacroPreset(int preset) {
    MacroHoldReleaseAll(4, "macro preset");
    // Quick combos: Ctrl+C, Ctrl+V, Alt+Tab, Win+D, Win+Shift+S.
    // v2.3.1: 5/6 = next/previous window by Z-order cycle (one
    // type-3 step), because plain Alt+Tab only bounces between
    // the two most recent windows.
    if (preset == 5 || preset == 6) {
        g_macros[g_macroSel].clear();
        MacroStep st; st.type = 3; st.data = preset == 5 ? 1 : -1;
        g_macros[g_macroSel].push_back(st);
        MacroSaveIni();
        Log("macro %d preset %d applied steps=%d", g_macroSel + 1,
            preset, (int)g_macros[g_macroSel].size());
        MacroSyncUi();
        return;
    }
    static const WORD combos[5][3] = {
        {VK_CONTROL, 'C', 0}, {VK_CONTROL, 'V', 0},
        {VK_MENU, VK_TAB, 0}, {VK_LWIN, 'D', 0},
        {VK_LWIN, VK_SHIFT, 'S'}};
    static const int lens[5] = {2, 2, 2, 2, 3};
    if (preset < 0 || preset > 4) return;
    g_macros[g_macroSel].clear();
    for (int i = 0; i < lens[preset]; i++) {
        MacroStep st; st.type = 0; st.code = combos[preset][i];
        st.scan = MapVirtualKeyW(st.code, MAPVK_VK_TO_VSC);
        st.down = true; st.delayMs = i ? 30 : 0;
        g_macros[g_macroSel].push_back(st);
    }
    for (int i = lens[preset] - 1; i >= 0; i--) {
        MacroStep st; st.type = 0; st.code = combos[preset][i];
        st.scan = MapVirtualKeyW(st.code, MAPVK_VK_TO_VSC);
        st.down = false; st.delayMs = 30;
        g_macros[g_macroSel].push_back(st);
    }
    MacroSaveIni();
    Log("macro %d preset %d applied steps=%d", g_macroSel + 1,
        preset, (int)g_macros[g_macroSel].size());
    MacroSyncUi();
}

// ---- button remap (Y1/Y2/Y3/M2/M3) + stick deadzones ----
// kind: 0=default(clear), 1=disabled(simple 6C), 2=gamepad,
//       3=keyboard usage, 4=mouse button (advanced 12 0A),
//       5=macro (HID byte-20 bit trigger v2.2.0, played in software)
struct RemapAction { const wchar_t* label; int kind; int code; };
static const RemapAction REMAP_ACTIONS[] = {
    {L"По умолчанию", 0, 0},
    {L"Отключена", 1, 0x00},
    {L"A", 2, 0x12}, {L"B", 2, 0x13}, {L"X", 2, 0x14}, {L"Y", 2, 0x15},
    {L"LB", 2, 0x16}, {L"RB", 2, 0x18}, {L"LT", 2, 0x17}, {L"RT", 2, 0x19},
    {L"L3 (клик лев. стика)", 2, 0x03}, {L"R3 (клик прав. стика)", 2, 0x08},
    {L"D-pad вверх", 2, 0x0D}, {L"D-pad вниз", 2, 0x0E},
    {L"D-pad влево", 2, 0x0F}, {L"D-pad вправо", 2, 0x10},
    {L"View", 2, 0x23}, {L"Menu", 2, 0x24},
    {L"Клавиша Esc", 3, 0x29}, {L"Клавиша Enter", 3, 0x28},
    {L"Клавиша Space", 3, 0x2C}, {L"Клавиша Tab", 3, 0x2B},
    {L"Мышь: левая кнопка", 4, 0x01}, {L"Мышь: правая кнопка", 4, 0x02},
    {L"Мышь: средняя кнопка", 4, 0x03},
    {L"Макрос 1", 5, 0}, {L"Макрос 2", 5, 1},
    {L"Макрос 3", 5, 2}, {L"Макрос 4", 5, 3},
    {L"Следующее окно", 6, 1}, {L"Предыдущее окно", 6, -1}, // v2.3.1
};
static const int REMAP_N = (int)(sizeof(REMAP_ACTIONS) / sizeof(REMAP_ACTIONS[0]));
struct RemapBtn { const wchar_t* name; BYTE ctrl; BYTE code; };
static const RemapBtn REMAP_BTNS[5] = {
    {L"Y1", 0x03, 0x1C}, {L"Y2", 0x03, 0x1D}, {L"Y3", 0x04, 0x1E},
    {L"M2", 0x04, 0x21}, {L"M3", 0x04, 0x22},
};
int WindowDirForRemapBtn(int btn) { // v2.3.1 kind 6
    if (btn < 0 || btn > 4) return 0;
    int a = g_gp.remap[btn];
    if (a < 0 || a >= REMAP_N) return 0;
    return REMAP_ACTIONS[a].kind == 6 ? REMAP_ACTIONS[a].code : 0;
}
int MacroIdxForRemapBtn(int btn) {
    if (btn < 0 || btn > 4) return -1;
    int a = g_gp.remap[btn];
    if (a < 0 || a >= REMAP_N) return -1;
    return REMAP_ACTIONS[a].kind == 5 ? REMAP_ACTIONS[a].code : -1;
}
static void MacroHookUpdate() {
    // v2.2.0: hooks only for recording; macro trigger is HID.
    bool need = g_macroRecording;
    if (need) MacroHooksInstall();
    else if (g_macroKbHook || g_macroMouseHook) MacroHooksRemove();
    Log("macro hook update need=%d", need ? 1 : 0);
}
static void RemapSyncLabels() {
    for (int i = 0; i < 5; i++) {
        if (!g_hGpRemapVal[i]) continue;
        int a = g_gp.remap[i];
        if (a < 0 || a >= REMAP_N) a = 0;
        SetWindowTextW(g_hGpRemapVal[i], T(REMAP_ACTIONS[a].label));
    }
}
// Write one mapping; returns HID write result. Caller updates
// g_gp.remap + ini only on success.
static bool GpWriteRemap(int btn, int actionIdx) {
    const RemapBtn& b = REMAP_BTNS[btn];
    const RemapAction& a = REMAP_ACTIONS[actionIdx];
    bool ok;
    if (a.kind == 1) { // disabled: simple command
        BYTE cmd[] = {0x07, 0x6C, 0x02, b.ctrl, b.code, 0x00, 0x01};
        ok = HidWrite(cmd, 7, "remap-disable");
    } else if (a.kind == 0) { // default: advanced clear, no map bytes
        BYTE cmd[] = {0x00, 0x12, 0x0A, b.ctrl, 0x01, 0x11, 0x01, b.code, 0x01};
        ok = HidWrite(cmd, 9, "remap-clear");
    } else if (a.kind == 5 || a.kind == 6) { // macro/window cycle: v2.2.0 HID-bit trigger in
        // software; clear any firmware mapping so the button does
        // nothing on its own. Assignment must not fail just
        // because the controller is away right now.
        BYTE cmd[] = {0x00, 0x12, 0x0A, b.ctrl, 0x01, 0x11, 0x01,
                      b.code, 0x01};
        bool wrote = HidWrite(cmd, 9, "remap-macro-hid-clear");
        Log("remap macro btn=%d firmware clear wrote=%d (assignment kept regardless)",
            btn, wrote ? 1 : 0);
        ok = true;
    } else { // advanced: type gamepad=1 keyboard=2 mouse=3
        BYTE type = (BYTE)(a.kind - 1);
        BYTE cmd[] = {0x00, 0x12, 0x0A, b.ctrl, 0x01, 0x11, 0x01,
                      b.code, type, (BYTE)a.code};
        ok = HidWrite(cmd, 10, "remap-advanced");
    }
    Log("remap %ls -> action %d kind=%d code=0x%02X ok=%d",
        b.name, actionIdx, a.kind, a.code, ok ? 1 : 0);
    return ok;
}
static void GpCycleRemap(int btn, int dir) {
    int cur = g_gp.remap[btn];
    if (cur < 0 || cur >= REMAP_N) cur = 0;
    int next = (cur + dir + REMAP_N) % REMAP_N;
    if (GpWriteRemap(btn, next)) {
        g_gp.remap[btn] = next;
        RemapSaveIni();
        wchar_t buf[128];
        swprintf(buf, 128, L"%s → %s", REMAP_BTNS[btn].name,
                 T(REMAP_ACTIONS[next].label));
        SetStatus(buf);
    } else {
        SetStatus(T(L"Геймпад не найден — переназначение не применено"));
    }
    RemapSyncLabels();
    MacroHookUpdate();
}
static bool GpApplyDeadzone(bool left, int pct) {
    if (pct < 0) pct = 0; if (pct > 50) pct = 50;
    BYTE cmd[] = {0x06, 0x3F, 0x06, (BYTE)(left ? 0x03 : 0x04),
                  (BYTE)pct, 0x01};
    bool ok = HidWrite(cmd, 6, left ? "deadzone-left" : "deadzone-right");
    if (ok) {
        if (left) g_gp.dzL = pct; else g_gp.dzR = pct;
        GpSaveIni();
    }
    Log("deadzone %s=%d%% ok=%d", left ? "left" : "right", pct, ok ? 1 : 0);
    return ok;
}


// ---- calibration (v1.9.8): sticks / triggers ----
// Protocol facts from the Linux kernel hid-lenovo-go driver
// (Derek J. Clark, reviewed patches on linux-input; corrected
// byte order by Aditya Dash): request via HidWrite data
// {0x00, CMD, SUB, CONTROLLER, ACTION}, wire 05 00 CMD SUB
// CTRL ACTION. Trigger CMD=0x0A SUB=0x04, joystick CMD=0x0C
// SUB=0x04; controller left=0x03, right=0x04; action 0x01
// start, 0x02 stop. Async status: command
// GET_DEVICE_STATUS=0xA0, data[0]=device type (2 joystick,
// 3 trigger), data[1]=status (0 unknown, 1 success,
// >=2 failure). Procedure per Lenovo support HT516008:
// rotate stick fully 2-3 turns and recenter. Gyro
// calibration targets were removed in v2.8.0 with the rest
// of the gyro support.
// Only protocol facts are used; code here is our own.
struct CalTarget {
    const wchar_t* label; const char* name;
    BYTE cmd, sub, ctrl; int devType; int timeoutSec; int kind;
    // kind: 0 stick, 1 trigger
};
static const CalTarget CAL_TARGETS[4] = {
    {L"Стик L",    "stick-left",    0x0C, 0x04, 0x03, 2, 30, 0},
    {L"Стик R",    "stick-right",   0x0C, 0x04, 0x04, 2, 30, 0},
    {L"Триггер L", "trigger-left",  0x0A, 0x04, 0x03, 3, 30, 1},
    {L"Триггер R", "trigger-right", 0x0A, 0x04, 0x04, 3, 30, 1},
};
static const wchar_t* CalLabel(int idx) {
    return (idx >= 0 && idx < 4) ? T(CAL_TARGETS[idx].label) : L"?";
}
static void CalInstruction(int idx, int remainSec, wchar_t* buf, int n) {
    const wchar_t* fmt = CAL_TARGETS[idx].kind == 0
        ? T(L"Вращай стик по кругу до упора 2–3 раза, верни в центр и нажми «Стоп/Готово». Осталось %d с")
        : T(L"Нажми триггер до упора несколько раз, отпусти и нажми «Стоп/Готово». Осталось %d с");
    swprintf(buf, n, fmt, remainSec);
}
static const wchar_t* CalReasonText(int idx, int reason) {
    // hid-lenovo-go docs: trigger 1/2/4/8, joystick
    // 0x0100/0x0200/0x0400/0x0800. User log trigger
    // failure bytes 00 07 = 0x0007 (bits 1|2|4).
    if (reason & 0x0808) return T(L"соединение контроллера изменилось");
    int kind = (idx >= 0) ? CAL_TARGETS[idx].kind : -1;
    if (kind == 1) return T(L"триггер нажат не до упора, не отпущен до конца или нажат меньше двух раз");
    if (kind == 0) return T(L"стик отклонён не до упора, не в центре или повёрнут меньше двух оборотов");
    return T(L"причина не расшифрована");
}
static void CalRenderInfo() {
    if (!g_hCalInfo) return;
    wchar_t b[320];
    if (g_calPhase == CAL_RUNNING && g_calActive >= 0) {
        DWORD el = GetTickCount() - g_calStartTick;
        int remain = g_calTimeoutSec - (int)(el / 1000);
        if (remain < 0) remain = 0;
        CalInstruction(g_calActive, remain, b, 320);
    } else if (g_calPhase == CAL_AWAITING && g_calLast >= 0) {
        swprintf(b, 320,
                 T(L"%s: стоп отправлен, жду ответ контроллера… В конце мотор может дважды дёрнуться"),
                 CalLabel(g_calLast));
    } else if (g_calPhase == CAL_DONE && g_calLast >= 0) {
        switch (g_calResult) {
            case 1: swprintf(b, 320, g_calStatusCode == 8
                        ? T(L"%s: калибровка завершена (ответ контроллера, статус %d)")
                        : T(L"%s: калибровка успешна (ответ контроллера)"),
                        CalLabel(g_calLast), g_calStatusCode); break;
            case 9: swprintf(b, 320, T(L"%s: контроллер вернул неизвестный статус %d — проверь результат вручную, подробности в логе"), CalLabel(g_calLast), g_calStatusCode); break;
            case 2: swprintf(b, 320, T(L"%s: калибровка не удалась — %s (статус %d, причина 0x%04X). Повтори по инструкции"), CalLabel(g_calLast), CalReasonText(g_calLast, g_calReason), g_calStatusCode, g_calReason); break;
            case 4: swprintf(b, 320, T(L"%s: калибровка отменена"), CalLabel(g_calLast)); break;
            case 5: swprintf(b, 320, T(L"%s: контроллеры отключились, калибровка прервана"), CalLabel(g_calLast)); break;
            case 6: swprintf(b, 320, T(L"Геймпад не найден — калибровка не запущена")); break;
            case 7: swprintf(b, 320, T(L"%s: не удалось отправить стоп калибровки — см. лог"), CalLabel(g_calLast)); break;
            case 8: swprintf(b, 320, T(L"%s: стоп отправлен по тайм-ауту, ответ контроллера не пришёл — проверь результат вручную, подробности в логе"), CalLabel(g_calLast)); break;
            default: swprintf(b, 320, T(L"%s: стоп отправлен, ответ контроллера не пришёл — проверь результат вручную, подробности в логе"), CalLabel(g_calLast)); break;
        }
    } else {
        swprintf(b, 320, T(L"Выбери, что калибровать. Одна калибровка за раз, контроллеры должны быть подключены. В конце мотор может дважды дёрнуться."));
    }
    SetWindowTextW(g_hCalInfo, b);
    InvalidateRect(g_hCalInfo, nullptr, TRUE);
}
static void CalSyncUi() {
    for (int i = 0; i < 4; i++) {
        HWND h = g_hCalBtn[i];
        if (!h) continue;
        bool active = g_calPhase == CAL_RUNNING && i == g_calActive;
        SetWindowTextW(h, active ? T(L"Стоп/Готово")
                                 : T(CAL_TARGETS[i].label));
        // One at a time: while running only the active Stop
        // button (and Cancel) work; while awaiting the verdict
        // all targets wait, so a status report can never be
        // attributed to the wrong calibration.
        EnableWindow(h, g_calPhase == CAL_IDLE ||
                        g_calPhase == CAL_DONE || active);
        InvalidateRect(h, nullptr, TRUE);
    }
    if (g_hCalCancel) {
        EnableWindow(g_hCalCancel, g_calPhase == CAL_RUNNING);
        InvalidateRect(g_hCalCancel, nullptr, TRUE);
    }
    CalRenderInfo();
}
static bool CalWrite(int idx, BYTE action, const char* reason) {
    const CalTarget& t = CAL_TARGETS[idx];
    BYTE cmd[] = {0x00, t.cmd, t.sub, t.ctrl, action};
    bool ok = HidWrite(cmd, 5, action == 0x01
                           ? "calibration-start" : "calibration-stop");
    Log("calibration %s action=%s reason=%s wire=05 00 %02X %02X %02X %02X ok=%d",
        t.name, action == 0x01 ? "start" : "stop", reason,
        t.cmd, t.sub, t.ctrl, action, ok ? 1 : 0);
    return ok;
}
static void CalFinish(int result, int statusCode) {
    g_calPhase = CAL_DONE;
    g_calResult = result;
    g_calStatusCode = statusCode;
    g_calActive = -1;
    if (g_hwnd) KillTimer(g_hwnd, 13);
    Log("calibration finished target=%s result=%d status=%d",
        g_calLast >= 0 ? CAL_TARGETS[g_calLast].name : "?", result,
        statusCode);
    wchar_t b[320];
    if (g_calLast >= 0) {
        switch (result) {
            case 1: swprintf(b, 320, statusCode == 8
                        ? T(L"%s: калибровка завершена (ответ контроллера, статус %d)")
                        : T(L"%s: калибровка успешна (ответ контроллера)"),
                        CalLabel(g_calLast), statusCode); SetStatus(b); break;
            case 9: swprintf(b, 320, T(L"%s: контроллер вернул неизвестный статус %d — проверь результат вручную, подробности в логе"), CalLabel(g_calLast), statusCode); SetStatus(b); break;
            case 2: swprintf(b, 320, T(L"%s: калибровка не удалась — %s (статус %d, причина 0x%04X). Повтори по инструкции"), CalLabel(g_calLast), CalReasonText(g_calLast, g_calReason), statusCode, g_calReason); SetStatus(b); break;
            case 4: swprintf(b, 320, T(L"%s: калибровка отменена"), CalLabel(g_calLast)); SetStatus(b); break;
            case 5: swprintf(b, 320, T(L"%s: контроллеры отключились, калибровка прервана"), CalLabel(g_calLast)); SetStatus(b); break;
            case 8: swprintf(b, 320, T(L"%s: стоп отправлен по тайм-ауту, ответ контроллера не пришёл — проверь результат вручную, подробности в логе"), CalLabel(g_calLast)); SetStatus(b); break;
            case 3: swprintf(b, 320, T(L"%s: стоп отправлен, ответ контроллера не пришёл — проверь результат вручную, подробности в логе"), CalLabel(g_calLast)); SetStatus(b); break;
            default: break; // 6/7: caller already set a specific status
        }
    }
    CalSyncUi();
}
// Send stop for the running calibration. Manual/timeout/
// cancel then wait up to 5 s for the A0 verdict.
static void CalStop(const char* reason) {
    if (g_calPhase != CAL_RUNNING || g_calActive < 0) return;
    int idx = g_calActive;
    g_calLast = idx;
    g_calStopReason = reason;
    bool ok = CalWrite(idx, 0x02, reason);
    if (!ok) {
        wchar_t b[320];
        swprintf(b, 320, T(L"%s: не удалось отправить стоп калибровки — см. лог"),
                 CalLabel(idx));
        SetStatus(b);
        CalFinish(7, -1);
        return;
    }
    // v2.0.0: 1 = success, 8 = completed (idle-stop reply seen
    // on hardware after a successful run); never show failure
    // for the 1-during / 8-after-stop sequence.
    if (g_calGotStatus == 1 || g_calGotStatus == 8) {
        CalFinish(1, g_calGotStatus); return;
    }
    if (g_calGotStatus == 2) { CalFinish(2, g_calGotStatus); return; }
    g_calPhase = CAL_AWAITING;
    g_calActive = -1;
    g_calAwaitDeadline = GetTickCount() + 5000;
    wchar_t b[320];
    if (strcmp(reason, "timeout") == 0)
        swprintf(b, 320, T(L"%s: время вышло — стоп отправлен автоматически, жду ответ контроллера…"), CalLabel(idx));
    else if (strcmp(reason, "cancel") == 0)
        swprintf(b, 320, T(L"%s: отмена — стоп отправлен, жду ответ контроллера…"), CalLabel(idx));
    else
        swprintf(b, 320, T(L"%s: стоп отправлен, жду ответ контроллера… В конце мотор может дважды дёрнуться"), CalLabel(idx));
    SetStatus(b);
    CalSyncUi();
}
static void CalCancel() {
    Log("calibration cancel requested phase=%d active=%d",
        g_calPhase, g_calActive);
    CalStop("cancel");
}
static void CalStart(int idx) {
    if (idx < 0 || idx > 3) return;
    if (g_calPhase == CAL_RUNNING) {
        wchar_t b[320];
        swprintf(b, 320, T(L"%s уже калибруется — нажми «Стоп/Готово» или «Отмена калибровки»"),
                 CalLabel(g_calActive));
        SetStatus(b);
        Log("calibration start %s refused: %s already running",
            CAL_TARGETS[idx].name,
            g_calActive >= 0 ? CAL_TARGETS[g_calActive].name : "?");
        return;
    }
    if (g_calPhase == CAL_AWAITING) {
        Log("calibration start %s refused: awaiting verdict for %s",
            CAL_TARGETS[idx].name,
            g_calLast >= 0 ? CAL_TARGETS[g_calLast].name : "?");
        return;
    }
    g_calLast = idx;
    // Detached controllers fail soft: no write into the void.
    if (HidEnumerate(true).empty()) {
        Log("calibration start %s: vendor HID not enumerated (detached)",
            CAL_TARGETS[idx].name);
        SetStatus(T(L"Геймпад не найден — калибровка не запущена"));
        CalFinish(6, -1);
        return;
    }
    if (!CalWrite(idx, 0x01, "button")) {
        wchar_t b[320];
        swprintf(b, 320, T(L"%s: не удалось отправить старт калибровки — контроллеры подключены? См. лог"),
                 CalLabel(idx));
        SetStatus(b);
        CalFinish(6, -1);
        return;
    }
    g_calPhase = CAL_RUNNING;
    g_calActive = idx;
    g_calResult = 0;
    g_calStatusCode = -1;
    g_calGotStatus = -1;
    g_calReason = 0;
    g_calTimeoutSec = CAL_TARGETS[idx].timeoutSec;
    g_calStartTick = GetTickCount();
    g_calLastShownSec = -1;
    if (g_hwnd) SetTimer(g_hwnd, 13, 250, nullptr);
    wchar_t b[320];
    CalInstruction(idx, g_calTimeoutSec, b, 320);
    SetStatus(b);
    CalSyncUi();
    // A on the gamepad must hit Stop, not whatever had focus
    // before; stick navigation is suspended while running.
    if (g_hCalBtn[idx]) {
        HWND prev = g_navFocus;
        g_navFocus = g_hCalBtn[idx];
        SetFocus(g_hCalBtn[idx]);
        if (prev && IsWindow(prev)) InvalidateRect(prev, nullptr, TRUE);
        InvalidateRect(g_hCalBtn[idx], nullptr, TRUE);
    }
}
static void CalButtonClicked(int idx) {
    if (g_calPhase == CAL_RUNNING && idx == g_calActive)
        CalStop("manual");
    else
        CalStart(idx); // refuses while another target runs
}
static void CalOnControllersDetached() {
    if (g_calPhase == CAL_RUNNING && g_calActive >= 0) {
        int idx = g_calActive;
        g_calLast = idx;
        Log("calibration %s aborted: controllers detached",
            CAL_TARGETS[idx].name);
        CalWrite(idx, 0x02, "detached"); // best effort, fails soft
        CalFinish(5, -1);
    } else if (g_calPhase == CAL_AWAITING) {
        Log("calibration awaiting verdict aborted: controllers detached");
        CalFinish(5, -1);
    }
}
static void CalShutdown() { // panel quitting: never leave it running
    if (g_calPhase == CAL_RUNNING && g_calActive >= 0) {
        Log("calibration %s stop on quit", CAL_TARGETS[g_calActive].name);
        CalWrite(g_calActive, 0x02, "quit");
    }
    g_calPhase = CAL_IDLE;
    g_calActive = -1;
    if (g_hwnd) KillTimer(g_hwnd, 13);
}
static void CalTick() { // timer 13, 250 ms, runs even hidden
    if (g_calPhase == CAL_RUNNING && g_calActive >= 0) {
        DWORD el = GetTickCount() - g_calStartTick;
        if (el >= (DWORD)g_calTimeoutSec * 1000) {
            CalStop("timeout");
            return;
        }
        int remain = g_calTimeoutSec - (int)(el / 1000);
        if (remain != g_calLastShownSec) {
            g_calLastShownSec = remain;
            CalRenderInfo();
        }
        static DWORD lastDetachCheck = 0;
        DWORD now = GetTickCount();
        if (now - lastDetachCheck >= 2000) {
            lastDetachCheck = now;
            if (HidEnumerate(true).empty())
                CalOnControllersDetached();
        }
    } else if (g_calPhase == CAL_AWAITING) {
        if ((long)(GetTickCount() - g_calAwaitDeadline) >= 0) {
            Log("calibration %s: no A0 status within 5 s after stop (%s)",
                g_calLast >= 0 ? CAL_TARGETS[g_calLast].name : "?",
                g_calStopReason);
            if (strcmp(g_calStopReason, "cancel") == 0)
                CalFinish(4, -1);
            else if (strcmp(g_calStopReason, "timeout") == 0)
                CalFinish(8, -1);
            else
                CalFinish(3, -1);
        }
    } else if (g_hwnd) {
        KillTimer(g_hwnd, 13);
    }
}
// A0 verdict delivered to the UI thread (WM_APP_CAL_STATUS).
// v2.0.0 layout cross-checked with hid-lenovo-go (lore.kernel.org
// linux-input, Aditya Dash / Derek J. Clark) and the user's
// hardware log: raw 04 00 A0 02 03 02 01 00 00 =
//   byte3 sub_cmd=0x02 (GET_CAL_STATUS), byte4 device_type =
//   controller (0x03 left / 0x04 right), byte5 data[0] =
//   calibration device (1 gyro, 2 joystick, 3 trigger),
//   byte6 data[1] = status (1 success, 2 failure; 8 seen on
//   hardware right after Stop following a success report =
//   completed/idle-stop reply, NOT failure), byte7..8 data[2..3]
//   = failure reason, big-endian (trigger 00 07 = 0x0007). The v1.9.8 parser read
//   dev=byte3/status=byte4 (controller id) and showed failure.
static void CalOnStatus(int devType, int ctrl, int status, int reason) {
    int idx = g_calPhase == CAL_RUNNING ? g_calActive : g_calLast;
    bool match = idx >= 0 && CAL_TARGETS[idx].devType == devType &&
                 CAL_TARGETS[idx].ctrl == ctrl &&
                 (g_calPhase == CAL_RUNNING ||
                  g_calPhase == CAL_AWAITING);
    if (match && status == 2) g_calReason = reason;
    Log("calibration status received dev=%d ctrl=%d status=%d reason=0x%04X phase=%d match=%d",
        devType, ctrl, status, reason, g_calPhase, match ? 1 : 0);
    if (!match) return; // duplicate / unrelated: logged above
    wchar_t b[320];
    if (g_calPhase == CAL_RUNNING) {
        if (status == 1 || status == 8 || status == 2) {
            // Keep the best verdict: a success (1) is never
            // overwritten by the completed reply (8) or vice versa.
            if (g_calGotStatus != 1) g_calGotStatus = status;
            if (status == 2)
                swprintf(b, 320, T(L"%s: контроллер сообщил об ошибке (статус %d) — нажми «Стоп/Готово»"), CalLabel(idx), status);
            else
                swprintf(b, 320, T(L"%s: контроллер сообщил об успехе — нажми «Стоп/Готово»"), CalLabel(idx));
            SetStatus(b);
        }
        return; // unknown: keep calibrating, verdict may follow
    }
    // Awaiting: this is the final verdict.
    if (status == 1 || status == 8) CalFinish(1, status);
    else if (status == 2) CalFinish(2, status);
    else if (status != 0) CalFinish(9, status); // unknown: show raw
    // unknown (0): keep waiting until the 5 s deadline
}
// Parse a GET_DEVICE_STATUS (0xA0) input report with the real
// layout above. Raw bytes always logged. Called from the
// listener thread and the status-query listen path; the verdict
// is posted to the UI thread, never handled here.
static bool CalParseStatusReport(const BYTE* buf, int n,
                                 const char* source) {
    int base = -1; // offset of sub_cmd byte
    if (n >= 3 && buf[0] == 0x04 && buf[1] == 0x00 && buf[2] == 0xA0)
        base = 3;
    else if (n >= 2 && buf[0] == 0x04 && buf[1] == 0xA0)
        base = 2;
    else if (n >= 1 && buf[0] == 0xA0)
        base = 1;
    if (base < 0 || n < base + 4) return false;
    int sub = buf[base], ctrl = buf[base + 1];
    int dev = buf[base + 2], status = buf[base + 3];
    int reason = (n > base + 5) ? ((buf[base + 4] << 8) | buf[base + 5]) : 0; // big-endian: trigger 00 07 = 0x0007
    char hex[64] = {}; int hp = 0;
    int m = n > 16 ? 16 : n;
    for (int i = 0; i < m && hp < 56; i++)
        hp += snprintf(hex + hp, sizeof(hex) - hp, "%s%02X",
                       i ? " " : "", buf[i]);
    Log("calibration status report (%s) len=%d [%s] parsed sub=%d ctrl=%d dev=%d status=%d reason=0x%04X",
        source, n, hex, sub, ctrl, dev, status, reason);
    if (sub == 0x02 && dev >= 1 && dev <= 3 && g_hwnd)
        PostMessageW(g_hwnd, WM_APP_CAL_STATUS,
                     (WPARAM)(dev | (ctrl << 8)),
                     (LPARAM)(status | (reason << 8)));
    return true;
}

// ---- Legion L/R buttons (v0.9) ----
// Presses stream in the vendor input reports (GoTweaks
// LegionButtonMonitor.TryParseGamepadSample, MIT): report
// 04 00 A1 (initialized) buttons base byte 16, report
// 04 3C 74 (detached/uninitialized) base byte 18; in that
// byte bit 0x80 = Legion L (Mode), bit 0x40 = Legion R
// (Share). No firmware remap source code for Legion L/R on
// Go 1 is documented (0x25/0x26 Desktop/Page are Go 2 front
// buttons), so actions are handled in software by a listener
// thread on a SEPARATE HID handle (writes keep their own).
// While Legion Space is installed its service may also react
// to the same press (double action); after removing it, only
// LunaControl handles the buttons.
static const wchar_t* LEGION_ACTIONS[] = {
    L"Ничего", L"Панель LunaControl", L"Оверлей",
    L"Скриншот", L"Ножницы", L"Клавиатура", L"Alt+Tab",
    L"Xbox Game Bar (Win+G)",
    L"Макрос 1", L"Макрос 2", L"Макрос 3", L"Макрос 4",
    L"Следующее окно", L"Предыдущее окно", // v2.3.1
};
static const int LEGION_N = 14;
static void LegionSyncLabels() {
    for (int i = 0; i < 2; i++) {
        int a = g_gp.legion[i];
        if (a < 0 || a >= LEGION_N) a = 0;
        if (g_hLegionVal[i])
            SetWindowTextW(g_hLegionVal[i], T(LEGION_ACTIONS[a]));
        int la = g_gp.legionLong[i];
        if (la < 0 || la >= LEGION_N) la = 0;
        if (g_hLegionLongVal[i])
            SetWindowTextW(g_hLegionLongVal[i], T(LEGION_ACTIONS[la]));
    }
}
static void LegionCycle(int btn, int dir, bool isLong = false) {
    int* slot = isLong ? &g_gp.legionLong[btn] : &g_gp.legion[btn];
    int cur = *slot;
    if (cur < 0 || cur >= LEGION_N) cur = 0;
    int next = (cur + dir + LEGION_N) % LEGION_N;
    *slot = next;
    IniSetInt("legion",
              isLong ? (btn == 0 ? "l_long" : "r_long")
                     : (btn == 0 ? "l" : "r"), next);
    LegionSyncLabels();
    wchar_t buf[128];
    if (isLong)
        swprintf(buf, 128, T(L"Legion %s (длинное) → %s"),
                 btn == 0 ? L"L" : L"R", T(LEGION_ACTIONS[next]));
    else
        swprintf(buf, 128, L"Legion %s → %s", btn == 0 ? L"L" : L"R",
                 T(LEGION_ACTIONS[next]));
    SetStatus(buf);
    Log("legion %s %saction -> %d", btn == 0 ? "L" : "R",
        isLong ? "long " : "", next);
}
static void TogglePanel();
static void SystemAction(int idx);
static bool OvEmbeddedEnabled();
static bool OvCycleLayout(const char* src);
static void OvToggleEmbedded(const char* src);
static bool SendKeys(const WORD* vks, int n, const char* what);
static void LegionDoAction(int btn, bool isLong = false, DWORD holdMs = 0) {
    int a = isLong ? g_gp.legionLong[btn] : g_gp.legion[btn];
    if (a < 0 || a >= LEGION_N) a = 0;
    Log("legion %s %spress hold=%lums -> action %d", btn == 0 ? "L" : "R",
        isLong ? "long " : "short ", holdMs, a);
    switch (a) {
        case 0: break; // nothing
        case 1: TogglePanel(); break;
        case 2: // overlay: embedded only (v1.2, external removed);
                // enables it if it was off
            OvToggleEmbedded("legion button");
            break;
        case 3: SystemAction(6); break;  // screenshot
        case 4: SystemAction(10); break; // snip
        case 5: SystemAction(2); break;  // keyboard
        case 6: SystemAction(7); break;  // alt-tab
        case 7: { // Xbox Game Bar Win+G
            WORD keys[] = {VK_LWIN, 'G'};
            SendKeys(keys, 2, "legion gamebar Win+G");
            break;
        }
        case 8: case 9: case 10: case 11:
            // Repeat only on long press: short fires on release,
            // when there is nothing left to hold. Long fires
            // while held and the listener state is reliable.
            MacroPlay(a - 8, "legion button",
                      isLong ? 2 : 0, isLong ? btn : -1);
            break;
        case 12: case 13: // v2.3.1 window cycle
            if (g_hwnd)
                PostMessageW(g_hwnd, WM_APP_WINDOW_CYCLE,
                             (WPARAM)(INT_PTR)(a == 12 ? 1 : -1), 0);
            break;
    }
}
static HANDLE g_legionStop = nullptr;
static HANDLE g_legionThread = nullptr;
// v1.9.1 long press: short fires on release (<600 ms), long
// fires once while held at >=600 ms; release after a long
// press does not fire short. State resets on disconnect
// without firing (detached controllers are safe).
static const DWORD LEGION_LONG_MS = 600;
struct LegionBtnState {
    bool down = false;
    DWORD downTick = 0;
    bool longFired = false;
};
static void LegionPostPress(int btn, bool isLong, DWORD holdMs) {
    if (g_hwnd)
        PostMessageW(g_hwnd, WM_APP_LEGION, (WPARAM)btn,
                     (LPARAM)(holdMs | (isLong ? (1u << 16) : 0u)));
}
// v2.2.0: extra buttons from the vendor report stream
// (proven layout, GyroDiag v0.2, 04 3C 74 01, base=18):
// byte base+2 (20) extra buttons Y1=80 Y2=40 Y3=20 M2=08
// M3=04. A1 reports (base=16) use the same relative offset.
// The gyro axes in the same reports are not read since
// v2.8.0 (gyro support removed).
static const BYTE EXTRA_BITS[5] = {0x80, 0x40, 0x20, 0x08, 0x04};
static const char* EXTRA_NAMES[5] = {"Y1", "Y2", "Y3", "M2", "M3"};
struct ExtraBtnState {
    bool extraDown[5] = {};
};
static ExtraBtnState g_eb;
// v2.6.3: latest extra-button byte for the stick cursor
// thread (Y1..M3 activation); 0 when the HID stream is down.
static void ExtraBtnReset() {
    g_eb = ExtraBtnState();
    InterlockedExchange(&g_extraBitsAtomic, 0);
}
static void ExtraBtnProcess(const BYTE* buf, int base, DWORD read) {
    if (base < 0 || read <= (DWORD)(base + 2)) return;
    BYTE extra = buf[base + 2];
    InterlockedExchange(&g_extraBitsAtomic, extra); // v2.6.3
    // Macro trigger: press edge of an assigned extra button.
    for (int i = 0; i < 5; i++) {
        bool down = (extra & EXTRA_BITS[i]) != 0;
        if (down && !g_eb.extraDown[i]) {
            int macroIdx = MacroIdxForRemapBtn(i);
            int winDir = WindowDirForRemapBtn(i);
            Log("extra button %s press (byte[%d]=%02X) macro=%d winDir=%d",
                EXTRA_NAMES[i], base + 2, extra, macroIdx + 1, winDir);
            if (macroIdx >= 0 && g_hwnd)
                PostMessageW(g_hwnd, WM_APP_MACRO_TRIGGER, (WPARAM)i, 0);
            if (winDir != 0 && g_hwnd)
                PostMessageW(g_hwnd, WM_APP_WINDOW_CYCLE,
                             (WPARAM)(INT_PTR)winDir, 0);
        }
        g_eb.extraDown[i] = down;
    }
}

// v2.6.3 stick cursor movement thread. Own XInput polling
// (~125 Hz) so movement stays smooth and independent of the
// HID report stream; Y1..M3 activation bits come from the
// vendor report stream (g_extraBitsAtomic), LT/RT from the
// same XInput state. Movement via MOUSEEVENTF_MOVE plus
// LT/RT mouse clicks (v2.6.4, see below), fractional
// accumulation, exponential smoothing, radial
// dead zone with rescale and a 1.5-power curve for fine
// control near the centre. Paused while the panel is open,
// the stick navigates there.
struct ScXiGamepad { WORD wButtons; BYTE bLT, bRT;
                     SHORT sLX, sLY, sRX, sRY; };
struct ScXiState { DWORD dwPacket; ScXiGamepad g; };
typedef DWORD (WINAPI *ScXiGetStateFn)(DWORD, ScXiState*);
static ScXiGetStateFn g_scXiGetState = nullptr;
static bool g_scXiTried = false;
static bool ScLoadXInput() {
    if (g_scXiTried) return g_scXiGetState != nullptr;
    g_scXiTried = true;
    const wchar_t* dlls[] = {L"xinput1_4.dll", L"xinput1_3.dll",
                             L"xinput9_1_0.dll"};
    for (auto d : dlls) {
        HMODULE m = LoadLibraryW(d);
        if (!m) continue;
        g_scXiGetState = (ScXiGetStateFn)GetProcAddress(m, "XInputGetState");
        if (g_scXiGetState) {
            Log("stick cursor: XInput loaded %s", ToUtf8(d).c_str());
            return true;
        }
    }
    Log("stick cursor: XInput not available");
    return false;
}
static HANDLE g_scThread = nullptr, g_scStop = nullptr;
// v2.6.4: synthetic mouse buttons currently held by the
// stick cursor, mirrored in atomics so StickCursorStop can
// release them even if the thread does not exit in time.
static volatile LONG g_scLeftDownAtomic = 0, g_scRightDownAtomic = 0;
static void ScSendButton(bool left, bool down) {
    INPUT in{}; in.type = INPUT_MOUSE;
    in.mi.dwFlags = left ? (down ? MOUSEEVENTF_LEFTDOWN
                                 : MOUSEEVENTF_LEFTUP)
                         : (down ? MOUSEEVENTF_RIGHTDOWN
                                 : MOUSEEVENTF_RIGHTUP);
    SendInput(1, &in, sizeof(INPUT));
    InterlockedExchange(left ? &g_scLeftDownAtomic
                             : &g_scRightDownAtomic, down ? 1 : 0);
}
static DWORD WINAPI StickCursorProc(LPVOID) {
    bool actDown = false, actQualified = false, toggleOn = false;
    bool wasActive = false;
    // v2.6.4 LT/RT clicks: physical trigger state with
    // hysteresis (press >= 64, release <= 32 of 255), the
    // synthetic buttons we hold, and an inhibit latch so a
    // trigger already held when the cursor activates (or
    // the mapping changes) cannot click until re-pressed.
    bool trigDown[2] = {false, false};   // LT, RT physical
    bool btnDown[2] = {false, false};    // left, right synthetic
    bool clickInhibit = true;
    LONG lastClicksMode = -1;
    auto setButton = [&](bool left, bool want, const char* why,
                         int raw) {
        bool& held = btnDown[left ? 0 : 1];
        if (held == want) return;
        held = want;
        ScSendButton(left, want);
        Log("stick cursor click %s %s (%s raw=%d)",
            left ? "left" : "right", want ? "down" : "up",
            why, raw);
    };
    auto releaseButtons = [&](const char* why) {
        setButton(true, false, why, -1);
        setButton(false, false, why, -1);
    };
    DWORD actDownTick = 0, lastTick = 0, sumTick = 0;
    double smoothX = 0, smoothY = 0, accumX = 0, accumY = 0;
    long sumX = 0, sumY = 0;
    int lastRawX = 0, lastRawY = 0;
    auto goInactive = [&](const char* why) {
        releaseButtons(why); // v2.6.4: never leave a button held
        clickInhibit = true;
        if (wasActive) Log("stick cursor inactive (%s)", why);
        wasActive = false;
        smoothX = smoothY = 0;
        accumX = accumY = 0;
        lastTick = 0;
    };
    while (WaitForSingleObject(g_scStop, 8) == WAIT_TIMEOUT) {
        if (!g_sc.enabled) {
            goInactive("disabled");
            actDown = false; actQualified = false; toggleOn = false;
            continue;
        }
        ScXiState st{};
        if (!ScLoadXInput() ||
            g_scXiGetState(0, &st) != ERROR_SUCCESS) {
            goInactive("no XInput gamepad");
            continue;
        }
        int act = ClampLong(g_sc.actBtn, 0, 7);
        BYTE extra = (BYTE)g_extraBitsAtomic;
        bool down = false;
        if (act >= 1 && act <= 5) down = (extra & EXTRA_BITS[act - 1]) != 0;
        else if (act == 6) down = st.g.bLT > 30;
        else if (act == 7) down = st.g.bRT > 30;
        // Activation delay (v2.2.3 rules): hold counts after
        // the delay, one toggle
        // per qualifying hold, short presses ignored.
        DWORD delayMs = (DWORD)ClampLong(g_sc.actDelay, 0, 30) * 100;
        const char* actName = act >= 1 && act <= 5 ? EXTRA_NAMES[act - 1]
                            : (act == 6 ? "LT" : (act == 7 ? "RT" : "none"));
        bool active;
        if (act == 0) {
            active = true;
            actQualified = false;
        } else {
            DWORD nowTick = GetTickCount();
            if (down && !actDown) {
                actDownTick = nowTick;
                actQualified = delayMs == 0;
                if (actQualified && g_sc.actMode != 0) {
                    toggleOn = !toggleOn;
                    Log("stick cursor toggle -> %d (button %s)",
                        toggleOn ? 1 : 0, actName);
                }
            } else if (down && !actQualified &&
                       nowTick - actDownTick >= delayMs) {
                actQualified = true;
                Log("stick cursor activation delay reached (button %s held %lu ms, delay %lu ms)",
                    actName, (unsigned long)(nowTick - actDownTick),
                    (unsigned long)delayMs);
                if (g_sc.actMode != 0) {
                    toggleOn = !toggleOn;
                    Log("stick cursor toggle -> %d (button %s)",
                        toggleOn ? 1 : 0, actName);
                }
            } else if (!down && actDown) {
                if (!actQualified && delayMs > 0)
                    Log("stick cursor short press ignored (button %s held %lu ms < delay %lu ms)",
                        actName, (unsigned long)(nowTick - actDownTick),
                        (unsigned long)delayMs);
                actQualified = false;
            }
            active = g_sc.actMode == 0 ? (down && actQualified) : toggleOn;
        }
        actDown = down;
        bool panelOpen = g_hwnd && IsWindowVisible(g_hwnd);
        if (!active || panelOpen) {
            goInactive(panelOpen ? "panel open" : "activation off");
            continue;
        }
        if (!wasActive) {
            Log("stick cursor active (stick=%ld act=%d mode=%ld delay=%ld sens=%ld/%ld dz=%ld clicks=%ld)",
                g_sc.stick, act, g_sc.actMode, g_sc.actDelay,
                g_sc.sensX, g_sc.sensY, g_sc.deadzone, g_sc.clicks);
            if (g_sc.clicks != 0 && (act == 6 || act == 7))
                Log("stick cursor clicks: %s is the activation button, its click is suppressed, the other trigger clicks",
                    act == 6 ? "LT" : "RT");
            // A trigger already held must be re-pressed to click.
            clickInhibit = st.g.bLT > 32 || st.g.bRT > 32;
            trigDown[0] = st.g.bLT >= 64;
            trigDown[1] = st.g.bRT >= 64;
            sumTick = GetTickCount();
            smoothX = smoothY = 0;
            sumX = sumY = 0;
            lastTick = 0;
        }
        wasActive = true;
        // v2.6.4 LT/RT clicks, only while enabled and active
        // (this point is past the panel/activation gate).
        {
            LONG clicksMode = ClampLong(g_sc.clicks, 0, 2);
            if (clicksMode != lastClicksMode) {
                if (lastClicksMode >= 0) {
                    releaseButtons("clicks setting changed");
                    clickInhibit = st.g.bLT > 32 || st.g.bRT > 32;
                    Log("stick cursor clicks mode -> %ld", clicksMode);
                }
                lastClicksMode = clicksMode;
            }
            if (st.g.bLT >= 64) trigDown[0] = true;
            else if (st.g.bLT <= 32) trigDown[0] = false;
            if (st.g.bRT >= 64) trigDown[1] = true;
            else if (st.g.bRT <= 32) trigDown[1] = false;
            if (clickInhibit && st.g.bLT <= 32 && st.g.bRT <= 32)
                clickInhibit = false;
            bool ltClick = trigDown[0] && act != 6; // activation wins
            bool rtClick = trigDown[1] && act != 7;
            bool wantLeft = false, wantRight = false;
            if (clicksMode == 1) { wantLeft = ltClick; wantRight = rtClick; }
            else if (clicksMode == 2) { wantLeft = rtClick; wantRight = ltClick; }
            if (clickInhibit) wantLeft = wantRight = false;
            setButton(true, wantLeft,
                      wantLeft ? (clicksMode == 1 ? "LT" : "RT")
                               : "trigger released",
                      clicksMode == 1 ? st.g.bLT : st.g.bRT);
            setButton(false, wantRight,
                      wantRight ? (clicksMode == 1 ? "RT" : "LT")
                                : "trigger released",
                      clicksMode == 1 ? st.g.bRT : st.g.bLT);
        }
        int rawX = g_sc.stick ? st.g.sRX : st.g.sLX;
        int rawY = g_sc.stick ? st.g.sRY : st.g.sLY;
        lastRawX = rawX; lastRawY = rawY;
        double nx = rawX / 32767.0;
        double ny = rawY / 32767.0; // XInput Y up = positive
        if (nx > 1) nx = 1; if (nx < -1) nx = -1;
        if (ny > 1) ny = 1; if (ny < -1) ny = -1;
        smoothX += 0.35 * (nx - smoothX);
        smoothY += 0.35 * (ny - smoothY);
        double mag = sqrt(smoothX * smoothX + smoothY * smoothY);
        double dz = ClampLong(g_sc.deadzone, 0, 50) / 100.0;
        double ux = 0, uy = 0;
        if (mag > dz && mag > 0) {
            double scaled = (mag - dz) / (1.0 - dz);
            if (scaled > 1) scaled = 1;
            double curved = pow(scaled, 1.5);
            ux = smoothX / mag * curved;
            uy = smoothY / mag * curved;
        }
        DWORD nowTick = GetTickCount();
        double dt = lastTick ? (nowTick - lastTick) / 1000.0 : 0.008;
        if (dt < 0.001) dt = 0.001;
        if (dt > 0.05) dt = 0.05;
        lastTick = nowTick;
        // sens 100 = 1200 px/s at full tilt, so the fresh
        // default 70 tops out near 840 px/s across the
        // 1920-wide screen in about 2.3 s.
        accumX += ux * (ClampLong(g_sc.sensX, 0, 300) / 100.0) * 1200.0 * dt;
        accumY += -uy * (ClampLong(g_sc.sensY, 0, 300) / 100.0) * 1200.0 * dt;
        long mx = (long)accumX, my = (long)accumY;
        if (mx != 0 || my != 0) {
            accumX -= mx; accumY -= my;
            INPUT in{}; in.type = INPUT_MOUSE;
            in.mi.dwFlags = MOUSEEVENTF_MOVE; // movement; clicks above
            in.mi.dx = mx; in.mi.dy = my;
            SendInput(1, &in, sizeof(INPUT));
            sumX += mx; sumY += my;
        }
        if (nowTick - sumTick >= 1000) {
            if (sumX != 0 || sumY != 0)
                Log("stick cursor move 1s sum dx=%ld dy=%ld stick=%s raw=%d,%d",
                    sumX, sumY, g_sc.stick ? "right" : "left",
                    lastRawX, lastRawY);
            sumX = sumY = 0;
            sumTick = nowTick;
        }
    }
    releaseButtons("thread stop"); // v2.6.4
    Log("stick cursor thread stopped");
    return 0;
}
static void StickCursorStart() {
    if (g_scThread) return;
    g_scStop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_scThread = CreateThread(nullptr, 0, StickCursorProc,
                              nullptr, 0, nullptr);
    Log("stick cursor thread started ok=%d", g_scThread ? 1 : 0);
}
static void StickCursorStop() {
    if (!g_scThread) return;
    SetEvent(g_scStop);
    WaitForSingleObject(g_scThread, 3000);
    // v2.6.4: if the thread did not release them itself,
    // release here so no synthetic button stays held.
    if (InterlockedExchange(&g_scLeftDownAtomic, 0)) {
        ScSendButton(true, false);
        Log("stick cursor click left up (stop fallback)");
    }
    if (InterlockedExchange(&g_scRightDownAtomic, 0)) {
        ScSendButton(false, false);
        Log("stick cursor click right up (stop fallback)");
    }
    CloseHandle(g_scThread); g_scThread = nullptr;
    CloseHandle(g_scStop); g_scStop = nullptr;
}
static DWORD WINAPI LegionListenerProc(LPVOID) {
    int diagLogged = 0;
    // v2.4.6: reopen backoff. Aul log showed err=1453 read
    // failures every second for minutes (sleep/reconnect), each
    // reopening the device and spamming the log. Back off
    // 1/2/5/10 s, log the first failure and a summary, reset on
    // the first successful read.
    int failStreak = 0;
    DWORD reopenDelayMs = 1000;
    auto backoffMs = [&]() -> DWORD {
        static const DWORD steps[] = {1000, 2000, 5000, 10000};
        int i = failStreak - 1;
        if (i < 0) i = 0;
        if (i > 3) i = 3;
        return steps[i];
    };
    LegionBtnState btn[2];
    DWORD lastReportTick = 0; // wake detection: reports gap
    bool idleFlagged = false; // no reports >= 5 s (pads asleep)
    bool firstReport = true;  // first report after (re)open
    while (WaitForSingleObject(g_legionStop, 0) != WAIT_OBJECT_0) {
        // (Re)open vendor interface on our own handle.
        HANDLE h = INVALID_HANDLE_VALUE;
        auto ifaces = HidEnumerate();
        for (auto& i : ifaces)
            if ((i.pid & 0xFFF0) == 0x61E0 || (i.pid & 0xFFF0) == 0x6180) {
                h = HidOpenPath(i.path);
                if (h != INVALID_HANDLE_VALUE)
                    Log("legion listener HID opened pid=%04X", i.pid);
                break;
            }
        if (h == INVALID_HANDLE_VALUE && !ifaces.empty())
            h = HidOpenPath(ifaces[0].path);
        if (h == INVALID_HANDLE_VALUE) {
            failStreak++;
            DWORD delay = backoffMs();
            if (failStreak == 1 || failStreak % 10 == 0)
                Log("legion listener: HID not found (streak=%d), retry in %lu ms",
                    failStreak, delay);
            if (WaitForSingleObject(g_legionStop, delay) == WAIT_OBJECT_0) break;
            continue;
        }
        btn[0] = LegionBtnState(); btn[1] = LegionBtnState();
        InterlockedExchange(&g_legionHidOpen, 1); // v2.7.2
        lastReportTick = GetTickCount();
        idleFlagged = false;
        firstReport = true;
        // (Re)connected: saved sleep may have been reset.
        // At the very first open sleep_min is not loaded yet
        // and the post is skipped; startup apply covers it.
        GpSleepPostReapply(1);
        ExtraBtnReset();
        while (WaitForSingleObject(g_legionStop, 0) != WAIT_OBJECT_0) {
            BYTE buf[64] = {};
            OVERLAPPED ov{}; ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            DWORD read = 0;
            BOOL ok = ReadFile(h, buf, sizeof(buf), &read, &ov);
            if (!ok && GetLastError() == ERROR_IO_PENDING) {
                // Wake at the long-press deadline even if no new
                // report arrives while the button is held.
                DWORD waitMs = 5000;
                DWORD now0 = GetTickCount();
                for (int i = 0; i < 2; i++)
                    if (btn[i].down && !btn[i].longFired) {
                        DWORD held = now0 - btn[i].downTick;
                        DWORD remain = held >= LEGION_LONG_MS
                                           ? 20
                                           : LEGION_LONG_MS - held;
                        if (remain < waitMs) waitMs = remain;
                    }
                HANDLE evs[2] = {ov.hEvent, g_legionStop};
                DWORD w = WaitForMultipleObjects(2, evs, FALSE, waitMs);
                if (w == WAIT_OBJECT_0)
                    ok = GetOverlappedResult(h, &ov, &read, FALSE);
                else {
                    CancelIoEx(h, &ov);
                    DWORD dummy = 0;
                    GetOverlappedResult(h, &ov, &dummy, TRUE);
                    CloseHandle(ov.hEvent);
                    if (w == WAIT_OBJECT_0 + 1) { CloseHandle(h); return 0; }
                    // timeout: fire due long presses, then re-arm
                    DWORD now1 = GetTickCount();
                    if (!idleFlagged &&
                        now1 - lastReportTick >= 5000) {
                        idleFlagged = true;
                        Log("legion listener reports idle >=5s (controllers asleep/idle)");
                    }
                    for (int i = 0; i < 2; i++)
                        if (btn[i].down && !btn[i].longFired &&
                            now1 - btn[i].downTick >= LEGION_LONG_MS) {
                            btn[i].longFired = true;
                            Log("legion %s long press (held %lums, timeout)",
                                i == 0 ? "L" : "R", now1 - btn[i].downTick);
                            LegionPostPress(i, true, now1 - btn[i].downTick);
                        }
                    continue;
                }
            }
            DWORD err = ok ? 0 : GetLastError();
            CloseHandle(ov.hEvent);
            if (!ok || read == 0) {
                failStreak++;
                reopenDelayMs = backoffMs();
                if (failStreak == 1 || failStreak % 10 == 0)
                    Log("legion listener read failed err=%lu read=%lu streak=%d, reopening in %lu ms",
                        err, read, failStreak, reopenDelayMs);
                for (int i = 0; i < 2; i++)
                    if (btn[i].down)
                        Log("legion %s press dropped (disconnect while held)",
                            i == 0 ? "L" : "R");
                btn[0] = LegionBtnState(); btn[1] = LegionBtnState();
                InterlockedExchange(&g_legionHidOpen, 0); // v2.7.2
                break;
            }
            InterlockedIncrement(&g_legionReports); // v2.7.2
            {
                DWORD nowRep = GetTickCount();
                InterlockedExchange(&g_legionLastReportTick,
                                    (LONG)nowRep);
                if (idleFlagged) {
                    // Reports resumed after sleep/idle: a button
                    // press woke the pads. The firmware may have
                    // reset the sleep setting while asleep, so
                    // re-apply the saved value now (UI thread).
                    Log("legion listener reports resumed after idle (wake)");
                    GpSleepPostReapply(2);
                } else if (firstReport) {
                    GpSleepPostReapply(1); // reopen, reports flowing
                }
                idleFlagged = false;
                firstReport = false;
                lastReportTick = nowRep;
            }
            if (failStreak > 0) {
                Log("legion listener recovered after %d failures", failStreak);
                failStreak = 0;
                reopenDelayMs = 1000;
            }
            CalParseStatusReport(buf, (int)read, "listener"); // v1.9.8
            int base = -1;
            if (read > 18 && buf[0] == 0x04 && buf[1] == 0x00 && buf[2] == 0xA1) {
                base = 16;
                // v1.8.5: A1 battery for the Gamepad section,
                // collected continuously here (no query window).
                if (buf[3] >= 1 && buf[3] <= 100)
                    InterlockedExchange(&g_gpBatLAtomic, buf[3]);
                if (buf[5] >= 1 && buf[5] <= 100)
                    InterlockedExchange(&g_gpBatRAtomic, buf[5]);
            }
            else if (read > 20 && buf[0] == 0x04 && buf[1] == 0x3C && buf[2] == 0x74)
                base = 18;
            if (diagLogged < 10) {
                char hex[80] = {}; int hp = 0;
                int m = read > 24 ? 24 : (int)read;
                for (int i = 0; i < m && hp < 72; i++)
                    hp += snprintf(hex + hp, sizeof(hex) - hp, "%s%02X",
                                   i ? " " : "", buf[i]);
                Log("legion listener report len=%lu base=%d [%s]", read, base, hex);
                diagLogged++;
            }
            if (base < 0) continue;
            ExtraBtnProcess(buf, base, read); // v2.2.0 macro trigger
            bool cur[2] = {(buf[base] & 0x80) != 0,
                           (buf[base] & 0x40) != 0};
            InterlockedExchange(&g_legionBtnAtomic,
                                (cur[0] ? 1 : 0) | (cur[1] ? 2 : 0));
            DWORD now = GetTickCount();
            for (int i = 0; i < 2; i++) {
                if (cur[i] && !btn[i].down) {
                    btn[i].down = true;
                    btn[i].downTick = now;
                    btn[i].longFired = false;
                    Log("legion %s press edge (byte[%d]=%02X)",
                        i == 0 ? "L" : "R", base, buf[base]);
                } else if (cur[i] && btn[i].down && !btn[i].longFired &&
                           now - btn[i].downTick >= LEGION_LONG_MS) {
                    btn[i].longFired = true;
                    Log("legion %s long press (held %lums)",
                        i == 0 ? "L" : "R", now - btn[i].downTick);
                    LegionPostPress(i, true, now - btn[i].downTick);
                } else if (!cur[i] && btn[i].down) {
                    DWORD hold = now - btn[i].downTick;
                    if (!btn[i].longFired) {
                        Log("legion %s short press (held %lums)",
                            i == 0 ? "L" : "R", hold);
                        LegionPostPress(i, false, hold);
                    } else {
                        Log("legion %s release after long (held %lums)",
                            i == 0 ? "L" : "R", hold);
                    }
                    btn[i].down = false;
                    btn[i].longFired = false;
                }
            }
        }
        CloseHandle(h);
        if (WaitForSingleObject(g_legionStop, reopenDelayMs) == WAIT_OBJECT_0) break;
    }
    Log("legion listener stopped");
    return 0;
}
static void LegionListenerStart() {
    if (g_legionThread) return;
    g_legionStop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_legionThread = CreateThread(nullptr, 0, LegionListenerProc,
                                   nullptr, 0, nullptr);
    Log("legion listener thread started ok=%d", g_legionThread ? 1 : 0);
    StickCursorStart(); // v2.6.3 stick cursor
}
static void LegionListenerStop() {
    StickCursorStop(); // v2.6.3
    if (!g_legionThread) return;
    SetEvent(g_legionStop);
    WaitForSingleObject(g_legionThread, 3000);
    CloseHandle(g_legionThread); g_legionThread = nullptr;
    CloseHandle(g_legionStop); g_legionStop = nullptr;
}

static const int GP_COLORS[6][3] = {
    {255,0,0},{0,255,0},{0,102,255},{138,43,226},{255,128,0},{255,255,255}
};


// ---------- system quick actions + battery ----------
// Actions target the window that was foreground before the panel
// opened (g_lastFg, captured in TogglePanel), never the panel.
static bool FgValid() {
    return g_lastFg && IsWindow(g_lastFg) && g_lastFg != g_hwnd &&
           !IsChild(g_hwnd, g_lastFg);
}

// Test (fullscreen/RSR, 2027-01-01): one focus path for opening
// the panel over a game and for returning focus to that game.
// Exclusive fullscreen can change the display mode and reclaim
// foreground after the first call, so a failed first attempt is
// retried briefly (timer 17) instead of being silently lost.
// Retries stop if the user deliberately switches to a third app.
static HWND g_focusRetryTarget = nullptr;
static HWND g_focusRetryFrom = nullptr;
static int g_focusRetryAttempt = 0;
static ULONGLONG g_focusRetryDeadline = 0;
static std::wstring WindowExeForLog(HWND h, DWORD* pidOut = nullptr) {
    DWORD pid = 0;
    if (h) GetWindowThreadProcessId(h, &pid);
    if (pidOut) *pidOut = pid;
    if (!pid) return L"-";
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,
                              FALSE, pid);
    if (!proc) return L"?";
    wchar_t img[MAX_PATH] = {};
    DWORD n = MAX_PATH;
    std::wstring out = L"?";
    if (QueryFullProcessImageNameW(proc, 0, img, &n) && img[0]) {
        out = img;
        size_t pos = out.find_last_of(L"\\/");
        if (pos != std::wstring::npos) out = out.substr(pos + 1);
        for (auto& ch : out) ch = towlower(ch);
    }
    CloseHandle(proc);
    return out;
}
static const char* WindowModeForLog(HWND h) {
    if (!h || !IsWindow(h)) return "none";
    if (IsIconic(h)) return "minimized";
    RECT rc{}; GetWindowRect(h, &rc);
    HMONITOR mon = MonitorFromWindow(h, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{}; mi.cbSize = sizeof(mi);
    bool covers = false;
    if (mon && GetMonitorInfoW(mon, &mi)) {
        covers = rc.left <= mi.rcMonitor.left + 2 &&
                 rc.top <= mi.rcMonitor.top + 2 &&
                 rc.right >= mi.rcMonitor.right - 2 &&
                 rc.bottom >= mi.rcMonitor.bottom - 2;
    }
    LONG style = GetWindowLongW(h, GWL_STYLE);
    bool framed = (style & WS_CAPTION) == WS_CAPTION ||
                  (style & WS_THICKFRAME) != 0;
    // SHQueryUserNotificationState can name a running D3D
    // fullscreen app, but it is system-wide, not per-window:
    // only use it when this window is the foreground one.
    if (covers && GetForegroundWindow() == h) {
        QUERY_USER_NOTIFICATION_STATE quns{};
        if (SUCCEEDED(SHQueryUserNotificationState(&quns)) &&
            quns == QUNS_RUNNING_D3D_FULL_SCREEN)
            return "d3d-fullscreen";
    }
    if (covers && !framed)
        return "fullscreen-like(borderless-or-exclusive)";
    if (covers) return "fullscreen-windowed";
    if (IsZoomed(h)) return "maximized";
    return "windowed";
}
static void LogWindowSnapshot(const char* event, const char* why,
                              HWND h) {
    DWORD pid = 0;
    std::wstring exe = WindowExeForLog(h, &pid);
    wchar_t title[128] = {};
    if (h && IsWindow(h)) GetWindowTextW(h, title, 128);
    RECT rc{};
    if (h && IsWindow(h)) GetWindowRect(h, &rc);
    LONG ex = (h && IsWindow(h)) ? GetWindowLongW(h, GWL_EXSTYLE) : 0;
    Log("%s (%s): hwnd=%p exe=%s pid=%lu mode=%s visible=%d iconic=%d topmost=%d rect=%ld,%ld-%ld,%ld title=%s",
        event, why, (void*)h, ToUtf8(exe.c_str()).c_str(), pid,
        WindowModeForLog(h),
        (h && IsWindowVisible(h)) ? 1 : 0,
        (h && IsIconic(h)) ? 1 : 0,
        (ex & WS_EX_TOPMOST) ? 1 : 0,
        rc.left, rc.top, rc.right, rc.bottom,
        ToUtf8(title).c_str());
}
static bool FocusWindowReliable(HWND target, const char* why,
                                bool makeTopmost,
                                bool restoreIconic) {
    if (!target || !IsWindow(target)) {
        Log("focus window (%s): target invalid hwnd=%p", why,
            (void*)target);
        return false;
    }
    HWND fgBefore = GetForegroundWindow();
    DWORD myTid = GetCurrentThreadId();
    DWORD fgTid = fgBefore
        ? GetWindowThreadProcessId(fgBefore, nullptr) : 0;
    DWORD targetTid = GetWindowThreadProcessId(target, nullptr);
    bool attachedFg = false, attachedTarget = false;
    if (fgTid && fgTid != myTid)
        attachedFg = AttachThreadInput(myTid, fgTid, TRUE) != FALSE;
    if (targetTid && targetTid != myTid && targetTid != fgTid)
        attachedTarget =
            AttachThreadInput(myTid, targetTid, TRUE) != FALSE;
    BOOL restoreOk = TRUE;
    if (restoreIconic && IsIconic(target))
        restoreOk = ShowWindow(target, SW_RESTORE);
    // Panel/overlay must stay in the topmost band. A game must
    // NOT be made permanently topmost; HWND_TOP is enough.
    SetLastError(0);
    BOOL posOk = SetWindowPos(
        target, makeTopmost ? HWND_TOPMOST : HWND_TOP,
        0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    DWORD posErr = posOk ? 0 : GetLastError();
    BOOL topOk = BringWindowToTop(target);
    SetLastError(0);
    BOOL fgOk = SetForegroundWindow(target);
    DWORD fgErr = fgOk ? 0 : GetLastError();
    HWND active = SetActiveWindow(target);
    HWND now = GetForegroundWindow();
    bool verified = now == target ||
                    (target == g_hwnd && now &&
                     IsChild(g_hwnd, now));
    DWORD pid = 0;
    std::wstring exe = WindowExeForLog(target, &pid);
    Log("focus window (%s): target=%p exe=%s pid=%lu mode=%s topmost=%d restoreOk=%d setWindowPosOk=%d posErr=%lu bringTopOk=%d setForegroundOk=%d fgErr=%lu attachedFg=%d attachedTarget=%d active=%p foregroundBefore=%p foregroundNow=%p verified=%d",
        why, (void*)target, ToUtf8(exe.c_str()).c_str(), pid,
        WindowModeForLog(target), makeTopmost ? 1 : 0,
        restoreOk ? 1 : 0, posOk ? 1 : 0, posErr,
        topOk ? 1 : 0, fgOk ? 1 : 0, fgErr,
        attachedFg ? 1 : 0, attachedTarget ? 1 : 0,
        (void*)active, (void*)fgBefore, (void*)now,
        verified ? 1 : 0);
    if (attachedTarget)
        AttachThreadInput(myTid, targetTid, FALSE);
    if (attachedFg)
        AttachThreadInput(myTid, fgTid, FALSE);
    return verified;
}
static void ScheduleFocusRetry(HWND target, HWND from,
                               const char* why) {
    if (!g_hwnd || !target || !IsWindow(target)) return;
    g_focusRetryTarget = target;
    g_focusRetryFrom = from;
    g_focusRetryAttempt = 0;
    g_focusRetryDeadline = GetTickCount64() + 1200;
    SetTimer(g_hwnd, 17, 150, nullptr);
    Log("focus retry scheduled (%s): target=%p from=%p deadlineMs=1200",
        why, (void*)target, (void*)from);
}
static void CancelFocusRetry(const char* why) {
    if (!g_focusRetryTarget) return;
    Log("focus retry cancelled (%s): target=%p attempts=%d",
        why, (void*)g_focusRetryTarget, g_focusRetryAttempt);
    g_focusRetryTarget = nullptr;
    g_focusRetryFrom = nullptr;
    if (g_hwnd) KillTimer(g_hwnd, 17);
}
static void FocusRetryTick() {
    HWND target = g_focusRetryTarget;
    if (!target || !IsWindow(target)) {
        CancelFocusRetry("target gone");
        return;
    }
    bool panelTarget = target == g_hwnd;
    if (panelTarget && !IsWindowVisible(g_hwnd)) {
        CancelFocusRetry("panel hidden");
        return;
    }
    if (!panelTarget && IsWindowVisible(g_hwnd)) {
        CancelFocusRetry("panel reopened");
        return;
    }
    HWND fg = GetForegroundWindow();
    if (fg == target || (panelTarget && fg && IsChild(g_hwnd, fg))) {
        Log("focus retry verified: target=%p attempts=%d",
            (void*)target, g_focusRetryAttempt);
        CancelFocusRetry("verified");
        return;
    }
    if (GetTickCount64() > g_focusRetryDeadline) {
        Log("focus retry gave up: target=%p foreground=%p exe=%s mode=%s attempts=%d",
            (void*)target, (void*)fg,
            ToUtf8(WindowExeForLog(fg).c_str()).c_str(),
            WindowModeForLog(fg), g_focusRetryAttempt);
        CancelFocusRetry("deadline");
        return;
    }
    // Do not steal focus back from a third app the user chose.
    // Explorer/null/the previous game are the expected transient
    // states while an exclusive-fullscreen game minimises or
    // restores its display mode.
    std::wstring fgExe = WindowExeForLog(fg);
    bool expected = !fg || fg == g_focusRetryFrom ||
                    fg == g_hwnd || fgExe == L"explorer.exe";
    if (!expected) {
        Log("focus retry stopped: third app foreground=%p exe=%s mode=%s",
            (void*)fg, ToUtf8(fgExe.c_str()).c_str(),
            WindowModeForLog(fg));
        CancelFocusRetry("third app");
        return;
    }
    g_focusRetryAttempt++;
    char why[64];
    snprintf(why, sizeof(why), "focus retry %d",
             g_focusRetryAttempt);
    bool ok = FocusWindowReliable(target, why, panelTarget,
                                  !panelTarget);
    if (panelTarget && ok) {
        // Keep the transparency backplate glued under the panel
        // after the topmost reassert.
        SyncPanelPlate("focus retry");
    }
    if (ok) CancelFocusRetry("retry verified");
}
static void HidePanelOnly(const char* why) {
    CancelFocusRetry(why);
    LogWindowSnapshot("panel hide (no focus restore)", why,
                      GetForegroundWindow());
    BOOL wasVisible = IsWindowVisible(g_hwnd);
    BOOL prev = ShowWindow(g_hwnd, SW_HIDE);
    Log("panel hide (%s): wasVisible=%d showWindowPrev=%d visibleNow=%d foregroundNow=%p exe=%s mode=%s",
        why, wasVisible ? 1 : 0, prev ? 1 : 0,
        IsWindowVisible(g_hwnd) ? 1 : 0,
        (void*)GetForegroundWindow(),
        ToUtf8(WindowExeForLog(GetForegroundWindow()).c_str()).c_str(),
        WindowModeForLog(GetForegroundWindow()));
    OvReassertTopmost(why);
}
static void HidePanelRestoreFg(const char* why = "hide panel") {
    HWND target = FgValid() ? g_lastFg : nullptr;
    LogWindowSnapshot("panel close target", why, target);
    CancelFocusRetry(why);
    BOOL wasVisible = IsWindowVisible(g_hwnd);
    BOOL prev = ShowWindow(g_hwnd, SW_HIDE);
    Log("panel hide (%s): wasVisible=%d showWindowPrev=%d visibleNow=%d foregroundAfterHide=%p exe=%s mode=%s",
        why, wasVisible ? 1 : 0, prev ? 1 : 0,
        IsWindowVisible(g_hwnd) ? 1 : 0,
        (void*)GetForegroundWindow(),
        ToUtf8(WindowExeForLog(GetForegroundWindow()).c_str()).c_str(),
        WindowModeForLog(GetForegroundWindow()));
    OvReassertTopmost(why);
    if (target) {
        bool ok = FocusWindowReliable(target, why, false, true);
        if (!ok) ScheduleFocusRetry(target, g_hwnd, why);
        // Preserve the old settling delay quick actions relied
        // on before sending keys to the restored window.
        Sleep(150);
        LogWindowSnapshot("panel close result", why,
                          GetForegroundWindow());
    }
}

// v2.3.1: cycle focus through top-level windows in Z-order.
// Plain Alt+Tab only bounces between the two most recent
// windows; here repeated presses keep walking the list. The
// candidate list is snapshotted and reused for 5 s, because
// focusing a window moves it to the front of the Z-order and a
// fresh enumeration would bounce straight back. After the
// pause the list is rebuilt from the then-current window.
static std::vector<HWND> g_winCycleList;
static int g_winCycleIdx = -1;
static DWORD g_winCycleTick = 0;
static bool WinCycleCandidate(HWND h) {
    if (!h || h == g_hwnd || !IsWindow(h) || !IsWindowVisible(h))
        return false;
    if (GetWindow(h, GW_OWNER) != nullptr) return false;
    LONG ex = GetWindowLongW(h, GWL_EXSTYLE);
    if (ex & WS_EX_TOOLWINDOW) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (!pid || pid == GetCurrentProcessId()) return false;
    wchar_t cls[128] = {};
    GetClassNameW(h, cls, 128);
    if (!wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW") ||
        !wcscmp(cls, L"Shell_TrayWnd") ||
        !wcscmp(cls, L"Windows.UI.Core.CoreWindow"))
        return false;
    // DWM-cloaked windows (other virtual desktops, UWP ghosts)
    // are not Alt-Tab targets either.
    BOOL cloaked = FALSE;
    if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED,
                                        &cloaked, sizeof(cloaked))) &&
        cloaked)
        return false;
    wchar_t title[256] = {};
    if (GetWindowTextW(h, title, 256) <= 0 || !title[0])
        return false;
    return true;
}
static BOOL CALLBACK WinCycleEnum(HWND h, LPARAM lp) {
    auto* v = (std::vector<HWND>*)lp;
    if (WinCycleCandidate(h)) v->push_back(h);
    return TRUE;
}
static void CycleWindow(int dir, const char* src) {
    if (dir == 0) dir = 1;
    dir = dir < 0 ? -1 : 1;
    bool panelWasOpen = g_hwnd && IsWindowVisible(g_hwnd);
    if (panelWasOpen) ShowWindow(g_hwnd, SW_HIDE);
    DWORD now = GetTickCount();
    bool reuse = !g_winCycleList.empty() && g_winCycleIdx >= 0 &&
                 now - g_winCycleTick < 5000;
    if (reuse) {
        // Drop windows closed since the snapshot.
        std::vector<HWND> alive;
        HWND cur = (g_winCycleIdx < (int)g_winCycleList.size())
                       ? g_winCycleList[g_winCycleIdx] : nullptr;
        int newIdx = -1;
        for (HWND h : g_winCycleList) {
            if (h == cur) newIdx = (int)alive.size();
            if (WinCycleCandidate(h)) alive.push_back(h);
        }
        g_winCycleList = alive;
        g_winCycleIdx = newIdx;
        if (g_winCycleList.size() < 2 || g_winCycleIdx < 0) reuse = false;
    }
    if (!reuse) {
        g_winCycleList.clear();
        EnumWindows(WinCycleEnum, (LPARAM)&g_winCycleList);
        HWND cur = GetForegroundWindow();
        if (!WinCycleCandidate(cur) && FgValid()) cur = g_lastFg;
        g_winCycleIdx = -1;
        for (int i = 0; i < (int)g_winCycleList.size(); i++)
            if (g_winCycleList[i] == cur) { g_winCycleIdx = i; break; }
        if (g_winCycleIdx < 0) g_winCycleIdx = dir > 0 ? -1 : 0;
    }
    std::string cand;
    for (int i = 0; i < (int)g_winCycleList.size() && i < 12; i++) {
        wchar_t t[96] = {};
        GetWindowTextW(g_winCycleList[i], t, 96);
        if (!cand.empty()) cand += " | ";
        cand += ToUtf8(t);
    }
    Log("window cycle dir=%d src=%s reuse=%d candidates=%d [%s]",
        dir, src, reuse ? 1 : 0, (int)g_winCycleList.size(),
        cand.c_str());
    if (g_winCycleList.empty()) {
        SetStatus(T(L"Нет окон для переключения"));
        return;
    }
    int n = (int)g_winCycleList.size();
    g_winCycleIdx = ((g_winCycleIdx + dir) % n + n) % n;
    g_winCycleTick = now;
    HWND target = g_winCycleList[g_winCycleIdx];
    if (IsIconic(target)) ShowWindow(target, SW_RESTORE);
    HWND fg = GetForegroundWindow();
    DWORD fgTid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
    DWORD myTid = GetCurrentThreadId();
    bool attached = false;
    if (fgTid && fgTid != myTid)
        attached = AttachThreadInput(myTid, fgTid, TRUE) != FALSE;
    BringWindowToTop(target);
    BOOL ok = SetForegroundWindow(target);
    SetActiveWindow(target);
    if (attached) AttachThreadInput(myTid, fgTid, FALSE);
    g_lastFg = target;
    wchar_t title[256] = {};
    GetWindowTextW(target, title, 256);
    Log("window cycle -> idx=%d/%d hwnd=%p title=%s setOk=%d attached=%d now=%p",
        g_winCycleIdx, n, (void*)target, ToUtf8(title).c_str(),
        ok ? 1 : 0, attached ? 1 : 0, (void*)GetForegroundWindow());
}

static bool SendKeys(const WORD* vks, int n, const char* what) {
    std::vector<INPUT> in;
    for (int i = 0; i < n; i++) {
        INPUT ip{}; ip.type = INPUT_KEYBOARD; ip.ki.wVk = vks[i];
        in.push_back(ip);
    }
    for (int i = n - 1; i >= 0; i--) {
        INPUT ip{}; ip.type = INPUT_KEYBOARD; ip.ki.wVk = vks[i];
        ip.ki.dwFlags = KEYEVENTF_KEYUP;
        in.push_back(ip);
    }
    UINT sent = SendInput((UINT)in.size(), in.data(), sizeof(INPUT));
    Log("system %s SendInput sent=%u/%u err=%lu", what, sent,
        (UINT)in.size(), sent == in.size() ? 0 : GetLastError());
    return sent == in.size();
}

// v2.1.4: the keyboard action toggles the touch keyboard.
// State comes from the actual keyboard window visibility, not a
// remembered bool, so closing the keyboard by hand (its own X)
// stays in sync with the next Legion R press.
// v2.1.5: on Windows 11 the IPTip_Main_Window is only a hidden
// stub (user log: visible=0 rect=0,0-0,0 on every press, so the
// toggle always showed and never hid). The real Win11 touch
// keyboard window belongs to TextInputHost.exe (class
// Windows.UI.Core.CoreWindow); TabTip.exe only launches it.
// Detection therefore enumerates top-level windows and logs
// every candidate owned by TabTip.exe / TextInputHost.exe /
// osk.exe (plus ApplicationFrameHost.exe windows whose title
// names the text input app, in case the frame hosts it).
// Open state = a visible candidate larger than 50x50 (the stub
// and hidden states are excluded); the largest such window
// wins. Hide posts WM_CLOSE to that window and verifies; if it
// is still visible, WM_SYSCOMMAND/SC_CLOSE, then SW_HIDE as the
// last resort -- each step logged. Show launches TabTip.exe
// as before (osk.exe only as fallback).
// v2.1.6: that fallback path worked but felt laggy and the
// keyboard sometimes did not reopen (user log): WM_CLOSE kills
// TextInputHost (new pid on every open), so reopening races the
// host startup, plus the 250 ms verify sleep on every close.
// Primary path is now the COM ITipInvocation::Toggle interface
// (CLSID 4CE576FA-83DC-4F88-951C-9D0782B4E376, IID
// 37C994E7-432B-4834-A2F7-DCE1F13B834B) -- the touch-keyboard
// toggle used by community tools; it shows/hides the keyboard
// without killing the host, so reopening is instant. The probe
// above still runs for status/log; rapid presses are debounced
// (400 ms); if COM creation or Toggle fails, the v2.1.5
// WM_CLOSE/show path runs as fallback. Log says which path.
static std::wstring WindowExeName(HWND w, DWORD* pidOut); // below
struct KbCandidate {
    HWND hwnd = nullptr;
    DWORD pid = 0;
    std::wstring proc;  // lower-case exe base name
    std::wstring cls;
    std::wstring title;
    RECT rc{};
    bool vis = false;   // IsWindowVisible && rect > 50x50
};
static BOOL CALLBACK KbEnumProc(HWND h, LPARAM lp) {
    auto* out = (std::vector<KbCandidate>*)lp;
    if (out->size() >= 32) return FALSE;
    DWORD pid = 0;
    std::wstring proc = WindowExeName(h, &pid);
    bool known = proc == L"tabtip.exe" ||
                 proc == L"textinputhost.exe" ||
                 proc == L"osk.exe";
    bool frameHost = proc == L"applicationframehost.exe";
    if (!known && !frameHost) return TRUE;
    KbCandidate c;
    c.hwnd = h;
    c.pid = pid;
    c.proc = proc;
    wchar_t buf[256] = {};
    GetClassNameW(h, buf, 256);
    c.cls = buf;
    buf[0] = 0;
    GetWindowTextW(h, buf, 256);
    c.title = buf;
    for (auto& ch : c.title)
        if (ch == L'\r' || ch == L'\n') ch = L' ';
    if (frameHost &&
        c.title.find(L"Text Input") == std::wstring::npos &&
        c.title.find(L"клавиатур") == std::wstring::npos &&
        c.title.find(L"Клавиатур") == std::wstring::npos)
        return TRUE; // some other UWP frame, not the keyboard
    GetWindowRect(h, &c.rc);
    c.vis = IsWindowVisible(h) &&
            (c.rc.right - c.rc.left) > 50 &&
            (c.rc.bottom - c.rc.top) > 50;
    out->push_back(c);
    return TRUE;
}
static bool KbStillOpen(HWND h) {
    if (!h || !IsWindow(h) || !IsWindowVisible(h)) return false;
    RECT rc{};
    GetWindowRect(h, &rc);
    return (rc.right - rc.left) > 50 && (rc.bottom - rc.top) > 50;
}
// ITipInvocation: undocumented but long-stable COM interface of
// the Windows touch keyboard (TabTip). Toggle(HWND) shows the
// keyboard if hidden and hides it if shown, anchored to the
// given window. Vtable: IUnknown (3 slots) + Toggle.
struct ITipInvocation : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Toggle(HWND hwnd) = 0;
};
static const CLSID CLSID_TipInvocation = {
    0x4CE576FA, 0x83DC, 0x4F88,
    {0x95, 0x1C, 0x9D, 0x07, 0x82, 0xB4, 0xE3, 0x76}};
static const IID IID_ITipInvocation = {
    0x37C994E7, 0x432B, 0x4834,
    {0xA2, 0xF7, 0xDC, 0xE1, 0xF1, 0x3B, 0x83, 0x4B}};
static bool ToggleKeyboardCom(HWND target) {
    HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    // S_FALSE = already initialized on this thread (fine, but then
    // we must not CoUninitialize); RPC_E_CHANGED_MODE = thread is
    // MTA, COM calls still work.
    bool uninit = (hrInit == S_OK);
    ITipInvocation* tip = nullptr;
    HRESULT hr = CoCreateInstance(
        CLSID_TipInvocation, nullptr,
        CLSCTX_INPROC_SERVER | CLSCTX_LOCAL_SERVER,
        IID_ITipInvocation, (void**)&tip);
    HRESULT hrToggle = E_FAIL;
    if (SUCCEEDED(hr) && tip) {
        hrToggle = tip->Toggle(target);
        tip->Release();
    }
    Log("keyboard toggle com target=%p init=0x%08lX create=0x%08lX "
        "toggle=0x%08lX",
        (void*)target, (unsigned long)hrInit, (unsigned long)hr,
        (unsigned long)hrToggle);
    if (uninit) CoUninitialize();
    return SUCCEEDED(hr) && SUCCEEDED(hrToggle);
}
static void ToggleKeyboard() {
    static DWORD lastToggleTick = 0;
    DWORD nowTick = GetTickCount();
    if (lastToggleTick && nowTick - lastToggleTick < 400) {
        Log("keyboard toggle debounce ignored dt=%lu ms",
            (unsigned long)(nowTick - lastToggleTick));
        return;
    }
    lastToggleTick = nowTick;
    std::vector<KbCandidate> cands;
    EnumWindows(KbEnumProc, (LPARAM)&cands);
    const KbCandidate* kb = nullptr;
    long long kbArea = 0;
    for (auto& c : cands) {
        Log("keyboard toggle candidate proc=%ls pid=%lu class=%ls "
            "title=%ls hwnd=%p visible=%d rect=%ld,%ld-%ld,%ld",
            c.proc.c_str(), c.pid, c.cls.c_str(), c.title.c_str(),
            (void*)c.hwnd, c.vis ? 1 : 0,
            c.rc.left, c.rc.top, c.rc.right, c.rc.bottom);
        if (!c.vis) continue;
        long long area = (long long)(c.rc.right - c.rc.left) *
                         (c.rc.bottom - c.rc.top);
        if (!kb || area > kbArea) { kb = &c; kbArea = area; }
    }
    // Keep the v2.1.4 probe line format for the chosen window
    // (or the stub / nothing when the keyboard is closed).
    if (kb) {
        Log("keyboard toggle probe class=%ls hwnd=%p visible=%d "
            "rect=%ld,%ld-%ld,%ld",
            kb->cls.c_str(), (void*)kb->hwnd, 1,
            kb->rc.left, kb->rc.top, kb->rc.right, kb->rc.bottom);
    } else if (!cands.empty()) {
        const KbCandidate& c = cands[0];
        Log("keyboard toggle probe class=%ls hwnd=%p visible=%d "
            "rect=%ld,%ld-%ld,%ld",
            c.cls.c_str(), (void*)c.hwnd, 0,
            c.rc.left, c.rc.top, c.rc.right, c.rc.bottom);
    } else {
        Log("keyboard toggle probe class=none hwnd=%p visible=%d "
            "rect=%ld,%ld-%ld,%ld",
            (void*)nullptr, 0, 0L, 0L, 0L, 0L);
    }
    Log("keyboard toggle probe candidates=%d open=%d proc=%ls "
        "class=%ls",
        (int)cands.size(), kb ? 1 : 0,
        kb ? kb->proc.c_str() : L"none",
        kb ? kb->cls.c_str() : L"none");
    HidePanelRestoreFg(); // panel behavior unchanged
    {
        HWND target = FgValid() ? g_lastFg
                      : (g_hwnd ? g_hwnd : GetDesktopWindow());
        if (ToggleKeyboardCom(target)) {
            Log("keyboard toggle path=com was_open=%d", kb ? 1 : 0);
            SetStatus(T(kb ? L"Клавиатура закрыта"
                           : L"Клавиатура открыта"));
            return;
        }
        Log("keyboard toggle path=fallback (COM failed)");
    }
    if (kb) {
        HWND h = kb->hwnd;
        BOOL ok = PostMessageW(h, WM_CLOSE, 0, 0);
        Log("keyboard toggle hide proc=%ls class=%ls hwnd=%p "
            "rect=%ld,%ld-%ld,%ld method=WM_CLOSE ok=%d err=%lu",
            kb->proc.c_str(), kb->cls.c_str(), (void*)h,
            kb->rc.left, kb->rc.top, kb->rc.right, kb->rc.bottom,
            ok ? 1 : 0, ok ? 0 : GetLastError());
        Sleep(250);
        if (KbStillOpen(h)) {
            ok = PostMessageW(h, WM_SYSCOMMAND, SC_CLOSE, 0);
            Log("keyboard toggle hide proc=%ls class=%ls hwnd=%p "
                "method=WM_SYSCOMMAND/SC_CLOSE ok=%d err=%lu",
                kb->proc.c_str(), kb->cls.c_str(), (void*)h,
                ok ? 1 : 0, ok ? 0 : GetLastError());
            Sleep(250);
        }
        if (KbStillOpen(h)) {
            ok = ShowWindow(h, SW_HIDE);
            Log("keyboard toggle hide proc=%ls class=%ls hwnd=%p "
                "method=SW_HIDE ok=%d err=%lu",
                kb->proc.c_str(), kb->cls.c_str(), (void*)h,
                ok ? 1 : 0, ok ? 0 : GetLastError());
        }
        Log("keyboard toggle hide result still_open=%d",
            KbStillOpen(h) ? 1 : 0);
        if (!KbStillOpen(h)) SetStatus(T(L"Клавиатура закрыта"));
        return;
    }
    const wchar_t* tabtip =
        L"C:\\Program Files\\Common Files\\microsoft shared\\ink\\TabTip.exe";
    HINSTANCE r = ShellExecuteW(nullptr, L"open", tabtip, nullptr,
                                nullptr, SW_SHOWNORMAL);
    Log("keyboard toggle show TabTip ShellExecute %ls result=%lld err=%lu",
        tabtip, (long long)(INT_PTR)r,
        (INT_PTR)r > 32 ? 0 : GetLastError());
    if ((INT_PTR)r <= 32) {
        r = ShellExecuteW(nullptr, L"open", L"osk.exe", nullptr,
                          nullptr, SW_SHOWNORMAL);
        Log("keyboard toggle show osk fallback result=%lld err=%lu",
            (long long)(INT_PTR)r, (INT_PTR)r > 32 ? 0 : GetLastError());
    }
    if ((INT_PTR)r > 32) SetStatus(T(L"Клавиатура открыта"));
}
static DWORD g_killArmTick = 0;
static void SystemAction(int idx) {
    static const char* names[13] = {
        "explorer", "taskmgr", "keyboard", "minimize", "close",
        "kill", "screenshot", "alttab", "esc", "hibernate", "snip",
        "nextwindow", "prevwindow"
    };
    Log("system action %s called (lastFg=%p valid=%d)",
        names[idx], (void*)g_lastFg, FgValid() ? 1 : 0);
    switch (idx) {
        case 0: case 1: {
            HidePanelRestoreFg();
            const wchar_t* exe = idx == 0 ? L"explorer.exe" : L"taskmgr.exe";
            HINSTANCE r = ShellExecuteW(nullptr, L"open", exe, nullptr,
                                        nullptr, SW_SHOWNORMAL);
            Log("system %s ShellExecute %ls result=%lld err=%lu",
                names[idx], exe, (long long)(INT_PTR)r,
                (INT_PTR)r > 32 ? 0 : GetLastError());
            break;
        }
        case 2: // touch keyboard toggle (v2.1.4): Legion R short
                // by default, Quick actions button, remap/macro
                // assignments to Keyboard all land here
            ToggleKeyboard();
            break;
        case 3: // minimize foreground window
            if (FgValid()) {
                HidePanelOnly("system minimize");
                BOOL ok = ShowWindow(g_lastFg, SW_MINIMIZE);
                Log("system minimize hwnd=%p ok=%d", (void*)g_lastFg, ok ? 1 : 0);
            } else { HidePanelRestoreFg(); Log("system minimize: no foreground window"); }
            break;
        case 4: // close foreground window
            if (FgValid()) {
                HWND target = g_lastFg;
                HidePanelOnly("system close");
                BOOL ok = PostMessageW(target, WM_CLOSE, 0, 0);
                Log("system close hwnd=%p PostMessage WM_CLOSE ok=%d err=%lu",
                    (void*)target, ok ? 1 : 0, ok ? 0 : GetLastError());
            } else { HidePanelRestoreFg(); Log("system close: no foreground window"); }
            break;
        case 5: { // terminate foreground process (two-click confirm)
            if (!FgValid()) {
                SetStatus(T(L"Нет активного окна для завершения задачи"));
                Log("system kill: no foreground window");
                break;
            }
            DWORD pid = 0;
            GetWindowThreadProcessId(g_lastFg, &pid);
            if (!pid || pid == GetCurrentProcessId()) {
                SetStatus(T(L"Завершение этой задачи запрещено"));
                Log("system kill: refused pid=%lu", pid);
                break;
            }
            wchar_t title[128] = {};
            GetWindowTextW(g_lastFg, title, 128);
            if (GetTickCount() - g_killArmTick > 5000) {
                g_killArmTick = GetTickCount();
                wchar_t b[256];
                swprintf(b, 256, T(L"Завершить «%s» (PID %lu)? Нажми ещё раз в течение 5 с"),
                         title[0] ? title : T(L"активное окно"), pid);
                SetStatus(b);
                Log("system kill armed pid=%lu title=%s", pid, ToUtf8(title).c_str());
                break;
            }
            g_killArmTick = 0;
            HANDLE proc = OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION,
                                      FALSE, pid);
            wchar_t img[MAX_PATH] = {};
            DWORD imgLen = MAX_PATH;
            if (proc) QueryFullProcessImageNameW(proc, 0, img, &imgLen);
            BOOL ok = proc && TerminateProcess(proc, 1);
            Log("system kill pid=%lu image=%s ok=%d err=%lu", pid,
                ToUtf8(img).c_str(), ok ? 1 : 0, ok ? 0 : GetLastError());
            if (proc) CloseHandle(proc);
            HidePanelRestoreFg();
            break;
        }
        case 6: { // screenshot Win+PrintScreen
            HidePanelRestoreFg();
            WORD keys[] = {VK_LWIN, VK_SNAPSHOT};
            SendKeys(keys, 2, "screenshot");
            break;
        }
        case 7: { // Alt+Tab to previous window
            HidePanelRestoreFg();
            WORD keys[] = {VK_MENU, VK_TAB};
            SendKeys(keys, 2, "alttab");
            break;
        }
        case 8: { // Esc to foreground window
            HidePanelRestoreFg();
            WORD keys[] = {VK_ESCAPE};
            SendKeys(keys, 1, "esc");
            break;
        }
        case 9: { // hibernate (replaces sleep per user: works better
                  // on handheld consoles)
            SYSTEM_POWER_CAPABILITIES caps{};
            NTSTATUS pst = CallNtPowerInformation(SystemPowerCapabilities,
                nullptr, 0, &caps, sizeof(caps));
            bool hiber = pst == 0 && caps.HiberFilePresent;
            Log("system hibernate capabilities status=%ld HiberFilePresent=%d SystemS4=%d",
                (long)pst, caps.HiberFilePresent ? 1 : 0,
                caps.SystemS4 ? 1 : 0);
            if (pst == 0 && !caps.HiberFilePresent) {
                SetStatus(T(L"Гибернация отключена в Windows (нет файла гибернации)"));
                Log("system hibernate refused: hibernation disabled");
                break;
            }
            HidePanelOnly("system hibernate");
            Log("system hibernate SetSuspendState(TRUE)");
            BOOL ok = SetSuspendState(TRUE, FALSE, FALSE);
            Log("system hibernate result ok=%d err=%lu", ok ? 1 : 0,
                ok ? 0 : GetLastError());
            if (!ok) {
                ShowWindow(g_hwnd, SW_SHOW);
                SetStatus(T(L"Гибернация не удалась — подробности в логе"));
            }
            break;
        }
        case 10: { // snipping tool: region capture for quick sending,
                   // no cropping of a full screenshot needed
            SetStatus(T(L"Ножницы: выдели область экрана — снимок попадёт в буфер обмена"));
            HidePanelRestoreFg();
            Sleep(150); // let the panel disappear from the capture
            WORD keys[] = {VK_LWIN, VK_SHIFT, 'S'};
            bool ok = SendKeys(keys, 3, "snip Win+Shift+S");
            Log("system snip method=SendInput Win+Shift+S ok=%d", ok ? 1 : 0);
            if (!ok) {
                HINSTANCE r = ShellExecuteW(nullptr, L"open",
                    L"ms-screenclip:", nullptr, nullptr, SW_SHOWNORMAL);
                Log("system snip fallback ms-screenclip: result=%lld err=%lu",
                    (long long)(INT_PTR)r,
                    (INT_PTR)r > 32 ? 0 : GetLastError());
                if ((INT_PTR)r <= 32) {
                    r = ShellExecuteW(nullptr, L"open", L"SnippingTool.exe",
                                      nullptr, nullptr, SW_SHOWNORMAL);
                    Log("system snip fallback SnippingTool.exe result=%lld err=%lu",
                        (long long)(INT_PTR)r,
                        (INT_PTR)r > 32 ? 0 : GetLastError());
                }
            }
            break;
        }
        case 11: CycleWindow(1, "quick action"); break;  // v2.3.1
        case 12: CycleWindow(-1, "quick action"); break;
    }
}
// Battery health via battery device IOCTLs (design vs full-charge
// capacity). Charge limit: no confident firmware code in the
// capability map from diagnostics, so it is not implemented.
struct BattQueryInfo { ULONG BatteryTag; ULONG InformationLevel; LONG AtRate; };
struct BattInfo {
    ULONG Capabilities; UCHAR Technology; UCHAR Reserved[3];
    UCHAR Chemistry[4]; ULONG DesignedCapacity; ULONG FullChargedCapacity;
    ULONG DefaultAlert1, DefaultAlert2, CriticalBias, CycleCount;
};
struct BattWaitStatus {
    ULONG BatteryTag, Timeout, PowerState, LowCapacity, HighCapacity;
};
struct BattStatus { ULONG PowerState, Capacity; LONG Voltage, Rate; };
struct BattLive {
    bool ok = false;        // health/capacity read
    bool statusOk = false;  // live capacity/rate read
    bool relative = false;  // capacity units are relative, not mWh
    int health = -1, cycles = -1;
    ULONG design = 0, full = 0, capacity = 0, powerState = 0;
    long rateMw = 0;        // + charging, - discharging (mW)
};
static bool ReadBatteryLive(BattLive* out, bool verbose) {
    static const GUID GUID_BATTERY =
        {0x72631E54,0x78A4,0x11D0,{0xBC,0xF7,0x00,0xAA,0x00,0xB7,0xB3,0x2A}};
    HDEVINFO devs = SetupDiGetClassDevsW(&GUID_BATTERY, nullptr, nullptr,
                                         DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devs == INVALID_HANDLE_VALUE) {
        if (verbose) Log("battery SetupDiGetClassDevs err=%lu", GetLastError());
        return false;
    }
    bool ok = false;
    for (DWORD i = 0; !ok; i++) {
        SP_DEVICE_INTERFACE_DATA dia{}; dia.cbSize = sizeof(dia);
        if (!SetupDiEnumDeviceInterfaces(devs, nullptr, &GUID_BATTERY, i, &dia)) break;
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(devs, &dia, nullptr, 0, &need, nullptr);
        if (!need) continue;
        std::vector<BYTE> buf(need);
        auto* det = (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)buf.data();
        det->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(devs, &dia, det, need, nullptr, nullptr))
            continue;
        HANDLE h = CreateFileW(det->DevicePath, GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            if (verbose) Log("battery open err=%lu", GetLastError());
            continue;
        }
        ULONG tag = 0, wait = 0, bytes = 0;
        BOOL qok = DeviceIoControl(h, 0x00294040 /*IOCTL_BATTERY_QUERY_TAG*/,
                                   &wait, sizeof(wait), &tag, sizeof(tag),
                                   &bytes, nullptr);
        if (verbose)
            Log("battery query tag ok=%d tag=%lu err=%lu", qok ? 1 : 0, tag,
                qok ? 0 : GetLastError());
        if (qok && tag) {
            BattQueryInfo qi{tag, 0 /*BatteryInformation*/, 0};
            BattInfo bi{};
            qok = DeviceIoControl(h, 0x00294044 /*IOCTL_BATTERY_QUERY_INFORMATION*/,
                                  &qi, sizeof(qi), &bi, sizeof(bi),
                                  &bytes, nullptr);
            if (verbose)
                Log("battery info ok=%d design=%lu full=%lu cycles=%lu caps=0x%lX err=%lu",
                    qok ? 1 : 0, bi.DesignedCapacity, bi.FullChargedCapacity,
                    bi.CycleCount, bi.Capabilities,
                    qok ? 0 : GetLastError());
            if (qok && bi.DesignedCapacity && bi.FullChargedCapacity) {
                out->design = bi.DesignedCapacity;
                out->full = bi.FullChargedCapacity;
                out->cycles = (int)bi.CycleCount;
                out->health = (int)((100ULL * bi.FullChargedCapacity) /
                                    bi.DesignedCapacity);
                out->relative =
                    (bi.Capabilities & 0x40000000UL) != 0; // CAPACITY_RELATIVE
                out->ok = true;
                ok = true;
            }
            BattWaitStatus ws{tag, 0, 0, 0, 0};
            BattStatus bs{};
            BOOL sok = DeviceIoControl(h, 0x0029404C /*IOCTL_BATTERY_QUERY_STATUS*/,
                                       &ws, sizeof(ws), &bs, sizeof(bs),
                                       &bytes, nullptr);
            if (verbose)
                Log("battery status ok=%d powerState=0x%lX capacity=%lu voltage=%ld rate=%ld err=%lu",
                    sok ? 1 : 0, bs.PowerState, bs.Capacity, bs.Voltage,
                    bs.Rate, sok ? 0 : GetLastError());
            if (sok) {
                out->statusOk = true;
                out->capacity = bs.Capacity;
                out->powerState = bs.PowerState;
                out->rateMw = bs.Rate;
            }
        }
        CloseHandle(h);
    }
    SetupDiDestroyDeviceInfoList(devs);
    return ok;
}
static bool ReadBatteryHealth(int* healthPct, int* cycleCount,
                              ULONG* design, ULONG* full) {
    BattLive bl;
    if (!ReadBatteryLive(&bl, true)) return false;
    *healthPct = bl.health; *cycleCount = bl.cycles;
    *design = bl.design; *full = bl.full;
    return true;
}

// v1.9.5: battery time estimate. Rate samples (abs mW) are
// smoothed over a rolling ~60 s window; the estimate shows
// only after >=4 samples spanning >=6 s in one mode
// (discharge or charge), otherwise "—". Sampling is throttled
// to one live read per 2 s from the 1 s header refresh.
struct BattEst {
    BattLive live;
    int mode = 0;          // -1 discharging, +1 charging, 0 idle/AC
    bool stable = false;
    double avgRateMw = 0;  // smoothed abs rate
    int minutes = -1;      // clamped 5..1440 when stable
};
static BattEst g_battEst;
static DWORD g_battLastSample = 0;
static std::vector<std::pair<DWORD, double>> g_battSamples; // tick, abs mW
static int g_battSampleMode = 0;
static void BattSample(bool force) {
    DWORD now = GetTickCount();
    if (!force && g_battLastSample &&
        now - g_battLastSample < 2000) return;
    g_battLastSample = now;
    BattLive bl;
    if (!ReadBatteryLive(&bl, force)) return;
    g_battEst.live = bl;
    int mode = 0;
    const long RATE_UNKNOWN = (long)0x80000000L;
    if (bl.statusOk && !bl.relative && bl.rateMw != RATE_UNKNOWN) {
        if (bl.rateMw < -500 || (bl.powerState & 0x2)) mode = -1;
        else if (bl.rateMw > 500 || (bl.powerState & 0x4)) mode = 1;
    }
    if (mode != g_battSampleMode) {
        g_battSamples.clear();
        g_battSampleMode = mode;
    }
    g_battEst.mode = mode;
    g_battEst.stable = false;
    g_battEst.minutes = -1;
    g_battEst.avgRateMw = 0;
    if (!mode || bl.rateMw == RATE_UNKNOWN) return;
    double absRate = bl.rateMw < 0 ? -(double)bl.rateMw : (double)bl.rateMw;
    if (absRate < 500 || absRate > 60000) return; // implausible
    g_battSamples.push_back({now, absRate});
    while (!g_battSamples.empty() &&
           now - g_battSamples.front().first > 60000)
        g_battSamples.erase(g_battSamples.begin());
    if (g_battSamples.size() < 4 ||
        now - g_battSamples.front().first < 6000) return;
    double sum = 0;
    for (auto& sm : g_battSamples) sum += sm.second;
    double avg = sum / (double)g_battSamples.size();
    double remainMwh = (mode < 0)
        ? (double)bl.capacity
        : (bl.full > bl.capacity ? (double)(bl.full - bl.capacity) : 0);
    if (avg <= 0 || remainMwh <= 0) return;
    double mins = remainMwh / avg * 60.0;
    if (mins < 5) mins = 5;
    if (mins > 1440) mins = 1440;
    g_battEst.avgRateMw = avg;
    g_battEst.minutes = (int)(mins + 0.5);
    g_battEst.stable = true;
    static int lastLoggedMin = -999, lastLoggedMode = 0;
    if (g_battEst.minutes != lastLoggedMin || mode != lastLoggedMode) {
        lastLoggedMin = g_battEst.minutes; lastLoggedMode = mode;
        Log("battery estimate mode=%d cap=%lu full=%lu rate=%ld avg=%.0f min=%d samples=%zu",
            mode, bl.capacity, bl.full, bl.rateMw, avg,
            g_battEst.minutes, g_battSamples.size());
    }
}
static std::wstring BattFmtMinutes(int mins) {
    wchar_t b[48];
    if (mins >= 60) swprintf(b, 48, T(L"~%d ч %02d мин"), mins / 60, mins % 60);
    else swprintf(b, 48, T(L"~%d мин"), mins);
    return b;
}
// v1.9.6: battery snapshot for the overlay thread (main thread
// publishes, overlay thread reads; same pattern as g_ovFan).
// estMin >= 0 only when the smoothed estimate is stable.
static volatile long g_ovBattPct = -1, g_ovBattAc = 0,
                     g_ovBattCharging = 0, g_ovBattEstMode = 0,
                     g_ovBattEstMin = -1;
static void OvPublishBatt() {
    SYSTEM_POWER_STATUS ps{};
    if (GetSystemPowerStatus(&ps) && ps.BatteryLifePercent != 255) {
        g_ovBattPct = ps.BatteryLifePercent;
        g_ovBattAc = ps.ACLineStatus == 1 ? 1 : 0;
        g_ovBattCharging = (ps.BatteryFlag & 8) ? 1 : 0;
    }
    g_ovBattEstMode = g_battEst.mode;
    g_ovBattEstMin = g_battEst.stable ? g_battEst.minutes : -1;
}
// Battery charge limit 80%: firmware feature 0x03010001, 1=on
// 0=off (GoTweaks MIT, LenovoWMIService.SetBatteryChargeLimit,
// CapabilityID.InstantBootAc). Readback after write; checkbox
// always shows the firmware value.
static const unsigned long ID_CHARGE_LIMIT = 0x03010001;
static long ReadChargeLimit() {
    HRESULT hr = E_FAIL;
    long v = GetFeature(ID_CHARGE_LIMIT, &hr);
    Log("charge limit read feature 0x%08lX = %ld hr=0x%08lX",
        ID_CHARGE_LIMIT, v, (unsigned long)hr);
    return SUCCEEDED(hr) ? v : -1;
}
static void ApplyChargeLimit(bool on) {
    HRESULT hr = SetFeature(ID_CHARGE_LIMIT, on ? 1 : 0, "charge-limit");
    Sleep(300);
    long back = ReadChargeLimit();
    if (g_hChargeLimit && back >= 0)
        SendMessageW(g_hChargeLimit, BM_SETCHECK,
                     back == 1 ? BST_CHECKED : BST_UNCHECKED, 0);
    bool ok = SUCCEEDED(hr) && back == (on ? 1 : 0);
    Log("charge limit set on=%d hr=0x%08lX readback=%ld ok=%d",
        on ? 1 : 0, (unsigned long)hr, back, ok ? 1 : 0);
    SetStatus(ok ? (on ? T(L"Ограничение заряда 80% включено")
                       : T(L"Ограничение заряда выключено (до 100%)"))
                 : T(L"Ограничение заряда: прошивка не подтвердила — см. лог"));
}
static void RefreshSystemSection() {
    if (g_hSysBatt) {
        SYSTEM_POWER_STATUS ps{};
        int pct = -1; bool charging = false, ac = false;
        if (GetSystemPowerStatus(&ps) && ps.BatteryLifePercent != 255) {
            pct = ps.BatteryLifePercent;
            charging = (ps.BatteryFlag & 8) != 0;
            ac = ps.ACLineStatus == 1;
        }
        BattSample(true); // v1.9.5: live capacity/rate + estimate
        const BattLive& bl = g_battEst.live;
        bool hok = bl.ok;
        int health = bl.health, cycles = bl.cycles;
        ULONG design = bl.design, full = bl.full;
        wchar_t b[384];
        const wchar_t* state = charging ? T(L"зарядка")
            : (ac ? T(L"от сети") : T(L"от батареи"));
        if (pct >= 0 && hok)
            swprintf(b, 384, T(L"Батарея %d%% (%s) · здоровье %d%% (%lu/%lu мВт·ч) · циклов %d"),
                     pct, state, health, full, design, cycles);
        else if (pct >= 0)
            swprintf(b, 384, T(L"Батарея %d%% (%s) · здоровье недоступно"),
                     pct, state);
        else
            swprintf(b, 384, T(L"Батарея: нет данных"));
        // v1.9.5: remaining Wh + smoothed rate + time estimate
        if (bl.statusOk && !bl.relative && bl.capacity) {
            wchar_t line2[192];
            double remainWh = bl.capacity / 1000.0;
            if (g_battEst.stable && g_battEst.mode < 0)
                swprintf(line2, 192,
                         T(L"Осталось %.1f Вт·ч · разряд %.1f Вт · %s"),
                         remainWh, g_battEst.avgRateMw / 1000.0,
                         BattFmtMinutes(g_battEst.minutes).c_str());
            else if (g_battEst.stable && g_battEst.mode > 0)
                swprintf(line2, 192,
                         T(L"Осталось %.1f Вт·ч · заряд %.1f Вт · до полной %s"),
                         remainWh, g_battEst.avgRateMw / 1000.0,
                         BattFmtMinutes(g_battEst.minutes).c_str());
            else if (ac && !charging)
                swprintf(line2, 192, T(L"Осталось %.1f Вт·ч · от сети"),
                         remainWh);
            else
                swprintf(line2, 192, T(L"Осталось %.1f Вт·ч · оценка —"),
                         remainWh);
            std::wstring all = std::wstring(b) + L"\n" + line2;
            SetWindowTextW(g_hSysBatt, all.c_str());
        } else {
            SetWindowTextW(g_hSysBatt, b);
        }
        Log("system battery pct=%d charging=%d ac=%d healthOk=%d health=%d cycles=%d cap=%lu rate=%ld estMin=%d",
            pct, charging ? 1 : 0, ac ? 1 : 0, hok ? 1 : 0, health, cycles,
            bl.capacity, bl.rateMw, g_battEst.minutes);
    }
    if (g_hChargeLimit) {
        long cl = ReadChargeLimit();
        if (cl >= 0)
            SendMessageW(g_hChargeLimit, BM_SETCHECK,
                         cl == 1 ? BST_CHECKED : BST_UNCHECKED, 0);
    }
    if (g_hSysMic) {
        bool mute = false;
        if (ReadMicMute(&mute))
            SendMessageW(g_hSysMic, BM_SETCHECK,
                         mute ? BST_CHECKED : BST_UNCHECKED, 0);
    }
}

// ---------- FPS limit via RTSS ----------
// Mechanism from open-source GoTweaks (MIT, RTSSFPSLimiter.cs):
// load RTSSHooks64.dll from the RTSS install dir (registry
// HKLM\Software\WOW6432Node\Unwinder\RTSS InstallDir), then
// LoadProfile("") / SetProfileProperty("FramerateLimit", &int, 4)
// / SaveProfile("") / UpdateProfiles() on the global profile.
// 0 = unlimited. Shared memory (RTSSSharedMemoryV2) is read-only
// for this; the hooks DLL profile API is the writable path.
typedef BOOL (WINAPI* RtssGetSetFn)(const char*, void*, DWORD);
typedef void (WINAPI* RtssProfileFn)(const char*);
typedef void (WINAPI* RtssUpdateFn)();
struct RtssFns {
    HMODULE mod = nullptr;
    RtssGetSetFn get = nullptr, set = nullptr;
    RtssProfileFn load = nullptr, save = nullptr;
    RtssUpdateFn update = nullptr;
    bool tried = false;
};
static RtssFns g_rtss;
static std::wstring RtssInstallDir() {
    wchar_t buf[MAX_PATH] = {}; DWORD sz = sizeof(buf);
    HKEY key = nullptr;
    const wchar_t* sub = L"Software\\WOW6432Node\\Unwinder\\RTSS";
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, sub, 0, KEY_READ, &key) != ERROR_SUCCESS &&
        RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"Software\\Unwinder\\RTSS", 0,
                      KEY_READ, &key) != ERROR_SUCCESS)
        return L"";
    LONG r = RegQueryValueExW(key, L"InstallDir", nullptr, nullptr,
                              (BYTE*)buf, &sz);
    RegCloseKey(key);
    return r == ERROR_SUCCESS ? std::wstring(buf) : std::wstring(L"");
}
static bool RtssLoad() {
    if (g_rtss.mod) return true;
    if (g_rtss.tried) return false;
    g_rtss.tried = true;
    std::wstring dir = RtssInstallDir();
    if (dir.empty()) { Log("rtss: InstallDir not in registry"); return false; }
    std::wstring dll = dir + L"\\RTSSHooks64.dll";
    g_rtss.mod = LoadLibraryW(dll.c_str());
    if (!g_rtss.mod) {
        Log("rtss: LoadLibrary %s failed err=%lu",
            ToUtf8(dll.c_str()).c_str(), GetLastError());
        return false;
    }
    g_rtss.get = (RtssGetSetFn)GetProcAddress(g_rtss.mod, "GetProfileProperty");
    g_rtss.set = (RtssGetSetFn)GetProcAddress(g_rtss.mod, "SetProfileProperty");
    g_rtss.load = (RtssProfileFn)GetProcAddress(g_rtss.mod, "LoadProfile");
    g_rtss.save = (RtssProfileFn)GetProcAddress(g_rtss.mod, "SaveProfile");
    g_rtss.update = (RtssUpdateFn)GetProcAddress(g_rtss.mod, "UpdateProfiles");
    Log("rtss: loaded %s get=%d set=%d load=%d save=%d update=%d",
        ToUtf8(dll.c_str()).c_str(), g_rtss.get ? 1 : 0, g_rtss.set ? 1 : 0,
        g_rtss.load ? 1 : 0, g_rtss.save ? 1 : 0, g_rtss.update ? 1 : 0);
    return g_rtss.get && g_rtss.set && g_rtss.load && g_rtss.save && g_rtss.update;
}
static int RtssReadFpsLimit() { // -1 unknown
    if (!RtssLoad()) return -1;
    g_rtss.load("");
    int v = -1;
    BOOL ok = g_rtss.get("FramerateLimit", &v, sizeof(v));
    Log("rtss: GetProfileProperty FramerateLimit ok=%d value=%d", ok ? 1 : 0, v);
    return ok ? v : -1;
}
static void FpsSyncUi() {
    if (g_hFpsInfo) {
        wchar_t b[96];
        if (g_fpsLimit < 0)
            swprintf(b, 96, T(L"RTSS не найден — лимит недоступен"));
        else if (g_fpsLimit == 0)
            swprintf(b, 96, T(L"Текущий лимит: выключен (глобальный профиль RTSS)"));
        else
            swprintf(b, 96, T(L"Текущий лимит: %d FPS (глобальный профиль RTSS)"),
                     g_fpsLimit);
        SetWindowTextW(g_hFpsInfo, b);
    }
    for (auto h : g_hFpsBtn) if (h) InvalidateRect(h, nullptr, TRUE);
    RefreshRtssSection(); // v2.5.7 status + install/start button
}
static void RefreshFpsSection() {
    g_fpsLimit = RtssReadFpsLimit();
    FpsSyncUi();
}
static void ApplyFpsLimit(int fps) {
    if (!RtssLoad()) {
        SetStatus(T(L"RTSS не найден — лимит FPS недоступен"));
        FpsSyncUi();
        return;
    }
    g_rtss.load("");
    int v = fps;
    BOOL ok = g_rtss.set("FramerateLimit", &v, sizeof(v));
    if (ok) { g_rtss.save(""); g_rtss.update(); }
    int back = RtssReadFpsLimit();
    Log("rtss: SetProfileProperty FramerateLimit=%d ok=%d readback=%d",
        fps, ok ? 1 : 0, back);
    g_fpsLimit = back;
    FpsSyncUi();
    wchar_t b[96];
    if (ok && back == fps)
        swprintf(b, 96, fps ? T(L"Лимит FPS: %d") : T(L"Лимит FPS выключен"), fps);
    else
        swprintf(b, 96, T(L"Лимит FPS не применился (прочитано %d) — см. лог"), back);
    SetStatus(b);
}

// ---------- v2.5.7: RTSS install/start (FPS limit section) ----------
// RTSS is a recommendation, not a requirement: sensors and frames
// are built-in, games usually have their own limiter, RTSS gives a
// smooth arbitrary limit (and stays a selectable frame source).
// Guru3D gives no stable direct installer file URL (official page
// only, spoof domains warned about), so when RTSS is absent the
// button opens the official page and waits up to 10 minutes for the
// installation to appear, then launches RTSS and verifies its
// shared memory (same cycle as v2.4.2). The RTSS profile is not
// edited by file: the FPS limit goes through the official
// RTSSHooks profile API above.
static const UINT WM_RTSS_EVENT = WM_APP + 2; // lp: stage >=1000 or result <=-10
static volatile LONG g_rtssBusy = 0;
static volatile LONG g_rtssLaunchErr = 0;
static bool ProcessRunning(const wchar_t* exeName) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{}; pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (!_wcsicmp(pe.szExeFile, exeName)) { found = true; break; }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}
static bool RtssSharedMemoryOk() {
    HANDLE h = OpenFileMappingA(FILE_MAP_READ, FALSE, "RTSSSharedMemoryV2");
    if (!h) return false;
    const uint8_t* base = (const uint8_t*)MapViewOfFile(h, FILE_MAP_READ, 0, 0, 0);
    bool ok = false;
    if (base) {
        uint32_t sig; memcpy(&sig, base, 4);
        ok = sig == 0x52545353u; // 'RTSS'
        UnmapViewOfFile(base);
    }
    CloseHandle(h);
    return ok;
}
// Status line + button in the FPS limit section: installed and
// running / installed, not running / not installed.
static void RefreshRtssSection() {
    bool installed = !RtssInstallDir().empty();
    bool running = installed && ProcessRunning(L"RTSS.exe");
    if (g_hRtssInfo) {
        SetWindowTextW(g_hRtssInfo, T(running
            ? L"RTSS: установлен и запущен"
            : installed ? L"RTSS: установлен, не запущен"
                        : L"RTSS: не установлен"));
        InvalidateRect(g_hRtssInfo, nullptr, TRUE);
    }
    if (g_hRtssBtn) {
        SetWindowTextW(g_hRtssBtn, T(g_rtssBusy ? L"Устанавливаю…"
            : running ? L"RTSS запущен"
            : installed ? L"Запустить RTSS" : L"Установить RTSS"));
        EnableWindow(g_hRtssBtn, !g_rtssBusy && !running);
        InvalidateRect(g_hRtssBtn, nullptr, TRUE);
    }
    Log("rtss section installed=%d running=%d busy=%d",
        installed ? 1 : 0, running ? 1 : 0, g_rtssBusy ? 1 : 0);
    TilesRefresh(); // v2.6.1: FPS tile shows the same RTSS state
}
// Returns 0 ok, 1 launch failed, 2 user cancelled the UAC prompt.
// RTSS may require administrator rights; CreateProcess fails with
// ERROR_ELEVATION_REQUIRED (740), so retry via ShellExecuteEx
// runas, keeping the minimized start.
static int LaunchRtssMinimized(const std::wstring& exe, DWORD& errOut) {
    STARTUPINFOW si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_SHOWMINNOACTIVE;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = L"\"" + exe + L"\"";
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(0);
    std::wstring dir = exe.substr(0, exe.find_last_of(L"\\/"));
    BOOL ok = CreateProcessW(exe.c_str(), cmdBuf.data(), nullptr, nullptr,
                             FALSE, 0, nullptr, dir.c_str(), &si, &pi);
    DWORD err = ok ? 0 : GetLastError();
    if (ok) { CloseHandle(pi.hThread); CloseHandle(pi.hProcess); }
    Log("rtss launch exe=%s ok=%d err=%lu",
        ToUtf8(exe.c_str()).c_str(), ok ? 1 : 0, err);
    errOut = err;
    if (ok) return 0;
    if (err != ERROR_ELEVATION_REQUIRED) return 1;
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = exe.c_str();
    sei.lpDirectory = dir.c_str();
    sei.nShow = SW_SHOWMINNOACTIVE;
    BOOL ok2 = ShellExecuteExW(&sei);
    DWORD err2 = ok2 ? 0 : GetLastError();
    if (ok2 && sei.hProcess) CloseHandle(sei.hProcess);
    Log("rtss launch runas exe=%s ok=%d err=%lu",
        ToUtf8(exe.c_str()).c_str(), ok2 ? 1 : 0, err2);
    errOut = err2;
    if (ok2) return 0;
    return err2 == ERROR_CANCELLED ? 2 : 1;
}
static void RtssStage(int code) {
    if (g_hwnd) PostMessageW(g_hwnd, WM_RTSS_EVENT, 0, code);
}
static DWORD WINAPI RtssInstallThread(LPVOID) {
    int result = -11;
    std::wstring dir = RtssInstallDir();
    bool running = ProcessRunning(L"RTSS.exe");
    Log("rtss install start running=%d dir=%s dataOk=%d",
        running ? 1 : 0, dir.empty() ? "-" : ToUtf8(dir.c_str()).c_str(),
        RtssSharedMemoryOk() ? 1 : 0);
    if (running && RtssSharedMemoryOk()) {
        result = -10; // already works
    } else {
        if (dir.empty()) {
            RtssStage(1005); // open official page, wait for install
            const wchar_t* page =
                L"https://www.guru3d.com/download/rtss-rivatuner-statistics-server-download/";
            HINSTANCE r = ShellExecuteW(nullptr, L"open", page,
                                        nullptr, nullptr, SW_SHOWNORMAL);
            Log("rtss install page open url=%s ok=%d",
                ToUtf8(page).c_str(), (INT_PTR)r > 32 ? 1 : 0);
            if ((INT_PTR)r <= 32) result = -26;
            else {
                // Wait up to 10 minutes for the user to download the
                // installer and finish the setup wizard.
                for (int i = 0; i < 1200 && dir.empty(); i++) {
                    Sleep(500);
                    dir = RtssInstallDir();
                }
                Log("rtss install wait dir=%s",
                    dir.empty() ? "-" : ToUtf8(dir.c_str()).c_str());
                if (dir.empty()) result = -27;
            }
        }
        if (result == -11 && !ProcessRunning(L"RTSS.exe")) {
            RtssStage(1003);
            std::wstring exe = dir + L"\\RTSS.exe";
            DWORD launchErr = 0;
            int lr = LaunchRtssMinimized(exe, launchErr);
            InterlockedExchange(&g_rtssLaunchErr, (LONG)launchErr);
            if (lr == 2) result = -25;
            else if (lr != 0) result = -23;
        }
        if (result == -11) {
            RtssStage(1004);
            bool data = false;
            for (int i = 0; i < 40 && !data; i++) {
                Sleep(500);
                data = RtssSharedMemoryOk();
            }
            Log("rtss install verify dataOk=%d", data ? 1 : 0);
            if (!data) result = -24;
        }
    }
    Log("rtss install done result=%d", result);
    InterlockedExchange(&g_rtssBusy, 0);
    // A fresh install may have appeared after RtssLoad() gave up:
    // let the FPS limit retry loading the hooks DLL.
    if (!g_rtss.mod) g_rtss.tried = false;
    RtssStage(result);
    return 0;
}
static void RtssInstallClicked() {
    if (g_rtssBusy) {
        SetStatus(T(L"RTSS: уже устанавливается…"));
        return;
    }
    InterlockedExchange(&g_rtssBusy, 1);
    RefreshRtssSection();
    HANDLE th = CreateThread(nullptr, 0, RtssInstallThread, nullptr, 0,
                             nullptr);
    if (th) CloseHandle(th);
    else {
        InterlockedExchange(&g_rtssBusy, 0);
        RefreshRtssSection();
        SetStatus(T(L"Не удалось начать загрузку — см. лог"));
        Log("rtss install thread failed err=%lu", GetLastError());
    }
}
static void RtssEvent(int code) {
    if (code >= 1000) { // install stage
        const wchar_t* msg = code == 1003 ? L"%s: запускаю…"
            : code == 1004 ? L"%s: проверяю, что данные пошли…"
            : L"%s: открыл официальную страницу guru3d — скачай установщик и пройди мастер установки, жду появления RTSS…";
        wchar_t b[220];
        swprintf(b, 220, T(msg), L"RTSS");
        SetStatus(b);
        RefreshRtssSection();
        return;
    }
    const wchar_t* msg = nullptr;
    switch (code) {
        case -10: msg = L"%s: уже работает, ничего менять не нужно"; break;
        case -11: msg = L"%s: установлен и запущен, данные идут"; break;
        case -23: msg = L"%s: не удалось запустить (ошибка %lu) — см. лог"; break;
        case -25: msg = L"%s: запуск отменён в запросе прав администратора — нажми кнопку ещё раз и подтверди запрос"; break;
        case -26: msg = L"%s: не удалось открыть официальную страницу загрузки — см. лог"; break;
        case -27: msg = L"%s: установка не появилась за 10 минут — скачай установщик со страницы guru3d, пройди мастер и нажми кнопку ещё раз"; break;
        default:  msg = L"%s: запущен, но данные не пошли за 20 секунд — см. лог"; break;
    }
    wchar_t b[320];
    if (code == -23)
        swprintf(b, 320, T(msg), L"RTSS",
                 (unsigned long)g_rtssLaunchErr);
    else
        swprintf(b, 320, T(msg), L"RTSS");
    SetStatus(b);
    RefreshFpsSection(); // limit value + RTSS status/button
}

static void OvCacheStats(long cpu, long gpu, long vr, long rpm, long mode);
static void OvUpdateWmiCache();
static double AdlxReadGpuTemp(); // defined with ADLX below
static std::wstring FmtVal(long v, const wchar_t* unit) {
    if (v < 0) return L"--";
    wchar_t b[32]; swprintf(b, 32, L"%ld%s", v, unit);
    return b;
}
static void RefreshStats() {
    long cpu = GetFeature(ID_CPU_TEMP);
    long gpu = GetFeature(ID_GPU_TEMP); // power-zone sensor, shown as PWR
    long vr  = GetFeature(ID_VR_TEMP);
    long rpm = GetFeature(ID_FAN_RPM);
    // Header: CPU/GPU is the one APU die temperature (ADLX,
    // same value as overlay/Task Manager); PWR is the
    // firmware power-zone sensor that used to be labelled
    // GPU here and disagreed with the overlay at idle.
    // If ADLX gives no temperature (Aul: -1), fall back to
    // the firmware CPU sensor so the value never vanishes.
    double dieT = AdlxReadGpuTemp();
    long die = dieT > 0 ? (long)(dieT + 0.5) : cpu;
    static int dieSrc = -1;
    int src = dieT > 0 ? 1 : 0;
    if (src != dieSrc) {
        dieSrc = src;
        Log("header CPU/GPU temp source=%s die=%ld pwr=%ld vr=%ld",
            src ? "ADLX" : "firmware CPU fallback", die, gpu, vr);
    }
    std::wstring s1 = L"CPU/GPU " + FmtVal(die, L"°C") +
                      L"    PWR " + FmtVal(gpu, L"°C") +
                      L"    VR " + FmtVal(vr, L"°C");
    { wchar_t cur[128]{}; GetWindowTextW(g_hStats1, cur, 128);
      if (s1 != cur) { SetWindowTextW(g_hStats1, s1.c_str());
                       InvalidateRect(g_hStats1, nullptr, TRUE); } }
    // Test header cards: same honest labels/values as the
    // plain lines above, one card per quantity.
    SetHeaderCard(0, L"CPU/GPU", FmtVal(die, L"°C"));
    SetHeaderCard(1, L"PWR", FmtVal(gpu, L"°C"));
    SetHeaderCard(2, L"VR", FmtVal(vr, L"°C"));
    BattSample(false); // v1.9.5: throttled live battery sampling
    OvPublishBatt();   // v1.9.6: share estimate with overlay
    SYSTEM_POWER_STATUS ps{};
    std::wstring batt = L"--";
    if (GetSystemPowerStatus(&ps) && ps.BatteryLifePercent != 255) {
        wchar_t b[96];
        bool charging = (ps.BatteryFlag & 8) != 0;
        bool ac = ps.ACLineStatus == 1;
        if (!ac && g_battEst.stable && g_battEst.mode < 0)
            swprintf(b, 96, L"%d%% · %s", ps.BatteryLifePercent,
                     BattFmtMinutes(g_battEst.minutes).c_str());
        else if (charging && g_battEst.stable && g_battEst.mode > 0) {
            wchar_t tf[64];
            swprintf(tf, 64, T(L"до полной %s"),
                     BattFmtMinutes(g_battEst.minutes).c_str());
            swprintf(b, 96, L"%d%% (%s · %s)", ps.BatteryLifePercent,
                     T(L"зарядка"), tf);
        } else if (!ac)
            swprintf(b, 96, L"%d%% (%s · —)", ps.BatteryLifePercent,
                     T(L"от батареи"));
        else
            swprintf(b, 96, L"%d%% (%s)", ps.BatteryLifePercent,
                     charging ? T(L"зарядка") : T(L"от сети"));
        batt = b;
    }
    std::wstring s2 = T(L"Кулер ") + FmtVal(rpm, T(L" об/мин")) + T(L"    Батарея ") + batt;
    { wchar_t cur[128]{}; GetWindowTextW(g_hStats2, cur, 128);
      if (s2 != cur) { SetWindowTextW(g_hStats2, s2.c_str());
                       InvalidateRect(g_hStats2, nullptr, TRUE); } }
    SetHeaderCard(4, T(L"Кулер"), FmtVal(rpm, T(L" об/мин")));
    SetHeaderCard(5, T(L"Батарея"), batt);
    long m = GetMode();
    if (m != g_curMode) {
        g_curMode = m; RefreshModeButtons();
        SyncLimitSlidersToMode(m, "external mode change");
    }
    OvCacheStats(cpu, gpu, vr, rpm, m);
    OvUpdateWmiCache();
}
static void UpdateFanLabels() {
    for (int i = 0; i < 10; i++) {
        wchar_t b[16];
        swprintf(b, 16, L"%d%%", SliderVal(g_hFanSlider[i]));
        SetWindowTextW(g_hFanVal[i], b);
    }
}
static void SetFanSliders(const int curve[10]) {
    for (int i = 0; i < 10; i++)
        SendMessageW(g_hFanSlider[i], TBM_SETPOS, TRUE, curve[i]);
    UpdateFanLabels();
}
static void LoadFanCurve(bool updateInitial = true) {
    std::vector<long> fan, sensor;
    if (ReadFanTable(fan, sensor, true) && fan.size() >= 10) {
        int curve[10];
        for (int i = 0; i < 10; i++) {
            long v = fan[i];
            if (v < 0) v = 0; if (v > 100) v = 100;
            curve[i] = (int)v;
            if (updateInitial) g_fanInitial[i] = (int)v;
            if (i < (int)sensor.size()) {
                wchar_t b[16]; swprintf(b, 16, L"%ld°C", sensor[i]);
                SetWindowTextW(g_hFanTemp[i], b);
            }
        }
        SetFanSliders(curve);
        g_fanLoaded = true;
        Log("fan curve read: %d %d %d %d %d %d %d %d %d %d",
            curve[0], curve[1], curve[2], curve[3], curve[4],
            curve[5], curve[6], curve[7], curve[8], curve[9]);
    } else {
        Log("fan curve read failed, sliders keep current values");
        SetFanSliders(g_fanInitial);
    }
}
// v0.3.6: every Fan_Set_Table format and manual-mode gate was proven
// rejected on the device (0x80041008, incl. unchanged curve), so apply
// is a single ui8x10-pct attempt. Success requires hr==0 AND readback
// match (v0.3.4 false success: requested==current gave match=1 with
// hr=0x80041008 and a gate was saved/left set).
static void ApplyFanCurve() {
    Log("ApplyFanCurve called");
    int curve[10];
    for (int i = 0; i < 10; i++) {
        int v = SliderVal(g_hFanSlider[i]);
        if (v < 0) v = 0; if (v > 100) v = 100;
        if (i > 0 && v < curve[i - 1]) v = curve[i - 1]; // non-decreasing
        curve[i] = v;
    }
    SetFanSliders(curve);
    bool lowHot = curve[8] < 50 || curve[9] < 50;
    int cur[10], sensor[10];
    for (int i = 0; i < 10; i++) { cur[i] = g_fanInitial[i]; sensor[i] = (i + 1) * 10; }
    bool readCur = false;
    {
        std::vector<long> f, s;
        if (ReadFanTable(f, s, true) && f.size() >= 10) {
            readCur = true;
            for (int i = 0; i < 10; i++) {
                cur[i] = (int)f[i];
                if (i < (int)s.size()) sensor[i] = (int)s[i];
            }
            Log("fan current before apply: %d %d %d %d %d %d %d %d %d %d",
                cur[0], cur[1], cur[2], cur[3], cur[4],
                cur[5], cur[6], cur[7], cur[8], cur[9]);
        } else Log("fan current before apply: read failed");
    }
    bool sameAsCur = readCur;
    for (int i = 0; i < 10; i++) if (curve[i] != cur[i]) sameAsCur = false;
    if (sameAsCur) {
        Log("fan apply: requested curve equals current, nothing written");
        SetStatus(T(L"Кривая уже такая — записывать нечего"));
        return;
    }
    SetStatus(T(L"Применяю кривую кулера…"));
    UpdateWindow(g_hwnd);
    std::vector<FanVariant> all = BuildFanVariants(curve, sensor);
    std::vector<FanVariant> variants;
    for (auto& v : all)
        if (strncmp(v.name, "gotweaks", 8) == 0 ||
            strncmp(v.name, "packed", 6) == 0 ||
            strcmp(v.name, "ui8x10-pct") == 0)
            variants.push_back(v);
    FanVariant var = variants[0];
    HRESULT hr = E_FAIL;
    bool match = false;
    for (auto& v : variants) {
        var = v;
        wchar_t sb[128];
        swprintf(sb, 128, T(L"Применяю кривую кулера (%hs)…"), v.name);
        SetStatus(sb); UpdateWindow(g_hwnd);
        hr = WriteFanVariant(var);
        Sleep(SUCCEEDED(hr) ? 600 : 250);
        match = false;
        std::vector<long> bf, bs;
        if (ReadFanTable(bf, bs) && bf.size() >= 10) {
            match = true;
            for (int i = 0; i < 10; i++) if (bf[i] != curve[i]) match = false;
            Log("fan apply variant %s: hr=0x%08lX readback %ld %ld %ld %ld %ld %ld %ld %ld %ld %ld match=%d",
                var.name, (unsigned long)hr,
                bf[0], bf[1], bf[2], bf[3], bf[4],
                bf[5], bf[6], bf[7], bf[8], bf[9], match ? 1 : 0);
        } else Log("fan apply variant %s: hr=0x%08lX readback failed",
                   var.name, (unsigned long)hr);
        if (SUCCEEDED(hr) && match) break;
    }
    bool success = SUCCEEDED(hr) && match;
    long mode = GetMode();
    g_curMode = mode;
    RefreshModeButtons();
    std::wstring status;
    if (success) {
        status = T(L"Кривая кулера применена");
        if (mode != MODE_CUSTOM)
            status += T(L". Учти: кривая действует в режиме Custom");
    } else {
        wchar_t b[192];
        swprintf(b, 192, T(L"Прошивка отклонила запись таблицы (0x%08lX) — пришли лог"),
                 (unsigned long)hr);
        status = b;
    }
    if (lowHot)
        status += T(L". Осторожно: низкая скорость на высокой температуре");
    SetStatus(status);
    Log("fan apply done hr=0x%08lX match=%d success=%d variant=%s mode=%ld lowHot=%d",
        (unsigned long)hr, match ? 1 : 0, success ? 1 : 0, var.name,
        mode, lowHot ? 1 : 0);
}
// SetFanCooling (LENOVO_GAMEZONE_DATA, in Data uint32 per diag) - may
// be the real full-speed fan control on Legion Go. Checkbox state is
// initialised from GetFanCoolingStatus at startup.
static long FanCoolingStatus(HRESULT* hrOut = nullptr) {
    long v = -1;
    HRESULT hr = CallInt(g_gamezonePath, L"LENOVO_GAMEZONE_DATA",
                         L"GetFanCoolingStatus", nullptr, 0, nullptr, 0,
                         L"Data", &v);
    if (hrOut) *hrOut = hr;
    return SUCCEEDED(hr) ? v : -1;
}
static void ApplyFanCooling(bool on) {
    Log("ApplyFanCooling on=%d called", on ? 1 : 0);
    long rpmBefore = GetFeature(ID_FAN_RPM);
    // Full Speed = feature 0x04020000 (Linux lenovo-wmi-fan-method
    // RFC); write it AND SetFanCooling, log both.
    HRESULT fhr = SetFeature(0x04020000, on ? 1 : 0, "fan-fullspeed");
    long fback = GetFeature(0x04020000);
    Log("fan fullspeed feature 0x04020000=%d hr=0x%08lX readback=%ld",
        on ? 1 : 0, (unsigned long)fhr, fback);
    HRESULT hr = CallInt(g_gamezonePath, L"LENOVO_GAMEZONE_DATA",
                         L"SetFanCooling", L"Data", on ? 1 : 0,
                         nullptr, 0, nullptr, nullptr);
    Log("SetFanCooling(%d) hr=0x%08lX rpmBefore=%ld",
        on ? 1 : 0, (unsigned long)hr, rpmBefore);
    if (FAILED(hr) && SUCCEEDED(fhr)) hr = S_OK; // feature path counts
    SetStatus(on ? T(L"Включаю полную скорость кулера…")
                 : T(L"Выключаю полную скорость кулера…"));
    UpdateWindow(g_hwnd);
    Sleep(3000);
    long rpmAfter = GetFeature(ID_FAN_RPM);
    HRESULT shr = 0;
    long st = FanCoolingStatus(&shr);
    Log("fan cooling after: status=%ld hr=0x%08lX rpmBefore=%ld rpmAfter=%ld",
        st, (unsigned long)shr, rpmBefore, rpmAfter);
    if (FAILED(hr)) {
        SendMessageW(g_hFanCooling, BM_SETCHECK,
                     on ? BST_UNCHECKED : BST_CHECKED, 0);
        wchar_t b[160];
        swprintf(b, 160, T(L"SetFanCooling отклонён (0x%08lX) — см. лог"),
                 (unsigned long)hr);
        SetStatus(b);
        return;
    }
    {
        std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
        WritePrivateProfileStringA("fan", "cooling", on ? "1" : "0",
                                   ToUtf8(ini.c_str()).c_str());
    }
    wchar_t b[192];
    swprintf(b, 192, T(L"Полная скорость кулера %s: %ld → %ld об/мин"),
             on ? T(L"включена") : T(L"выключена"), rpmBefore, rpmAfter);
    SetStatus(b);
    RefreshStats();
}
static void FanPreset(const int curve[10], const wchar_t* name) {
    SetFanSliders(curve);
    wchar_t b[128];
    swprintf(b, 128, T(L"Пресет «%s» на ползунках — нажми «Применить кривую»"), name);
    SetStatus(b);
}

static void RefreshDisplayButtons() {
    for (int i = 0; i < 4; i++) if (g_hResBtn[i]) InvalidateRect(g_hResBtn[i], nullptr, TRUE);
    for (int i = 0; i < 2; i++) if (g_hHzBtn[i]) InvalidateRect(g_hHzBtn[i], nullptr, TRUE);
}
static void UpdateBrightLabel() {
    wchar_t b[16]; swprintf(b, 16, L"%d%%", SliderVal(g_hBright));
    SetWindowTextW(g_hBrightVal, b);
}
static void UpdateVolLabel() {
    wchar_t b[16]; swprintf(b, 16, L"%d%%", SliderVal(g_hVol));
    SetWindowTextW(g_hVolVal, b);
}

static bool FileExistsW(const std::wstring& path) {
    DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

// ---- Embedded overlay (v1.0) ----
// LunaOverlay v3.10 embedded into LunaControl: same metrics,
// block order FPS/PWR/LIM/CPU/GPU/RAM/VRAM/VR/FAN/BAT/PING/FT
// + frame-time graph last, font 14 / offset 2 defaults, colors
// and per-block toggles. FPS/frametime from the built-in ETW
// capture or RTSS, hardware sensors built-in (ADLX + Windows,
// v2.5.8: the sensor-source choice and HWiNFO reading are
// gone), fan/VR/LIM from
// LunaControl's existing Lenovo WMI connection (cached by the
// main thread, no second WMI poller). Overlay window lives in
// its own thread: topmost, layered per-pixel alpha, click-
// through, no activation. Layouts: 0=top row, 1=left column,
// 2=hidden. Ctrl+Alt+O cycles layouts, registered only while
// the embedded overlay is enabled. The external LunaOverlay UI
// was removed in v1.2: the embedded overlay replaces it, and
// the Legion overlay action always drives the embedded one
// (enabling it if off).
// Settings: lunacontrol.ini [overlay] + [blocks] + [colors];
// on first run, font/offset/colors/blocks are imported from a
// neighbouring overlay.ini if present (enabled stays off).
// Alert highlighting (v1.2): block values turn yellow/red live
// when thresholds cross (see OvBuildSegments), checkbox in UI.
enum OvBlock {
    // OVB_PWRT (power-zone temperature) sits right before
    // OVB_PWR (watts) so temperature and power read together.
    OVB_FPS = 0, OVB_PWRT, OVB_PWR, OVB_LIM, OVB_CPU, OVB_GPU,
    OVB_RAM, OVB_VRAM, OVB_VR, OVB_FAN, OVB_BAT, OVB_PING,
    OVB_FT, OVB_GRAPH, OVB_COUNT
};
static const char* OV_BLOCK_KEYS[OVB_COUNT] = {
    "fps", "pwrt", "pwr", "lim", "cpu", "gpu", "ram", "vram",
    "vr", "fan", "bat", "ping", "ft", "graph"
};
static const wchar_t* OV_BLOCK_LABELS[OVB_COUNT] = {
    L"FPS", L"PWR °C", L"PWR", L"LIM", L"CPU", L"GPU", L"RAM",
    L"VRAM", L"VR", L"FAN", L"BAT", L"PING", L"FT", T(L"График")
};
struct OvCfg {
    bool enabled = false;
    int layout = 0; // 0 top, 1 left, 2 hidden
    int fontSize = 16, topOffset = 2, opacity = 255; // v2.4.7 fresh default 16
    bool labels = true;
    int palette = 0; // 0 classic 1 neon 2 pastel 3 mono 4 warm
    bool alerts = true; // v1.2 threshold highlighting
    bool batTime = true; // v1.9.6 battery time in BAT block
    int frameSource = 0; // v2.5.1: 0 own ETW, 1 RTSS, 2 auto
    int style = 0; // v2.6.5: 0 classic, 1 Steam Deck top bar
    int classicLayout = 0; // v2.6.6: classic top/left, kept while Deck/hidden
    bool bgPlate = true; // v2.9.0: dark plate behind classic overlay text
    int bgTransparency = 35; // v2.9.0: plate transparency percent 0..90 (0=opaque)
    bool textOutline = false; // v2.9.0: dark outline around classic text
    bool blocks[OVB_COUNT];
    COLORREF colFps = RGB(120,255,140), colCpu = RGB(80,220,255),
             colGpu = RGB(255,160,80), colRam = RGB(255,220,90),
             colVram = RGB(255,140,200), colFan = RGB(255,255,255),
             colPwr = RGB(255,255,255), colBat = RGB(255,255,255),
             colLim = RGB(255,255,255);
    OvCfg() { for (int i = 0; i < OVB_COUNT; i++) blocks[i] = true; }
};
static OvCfg g_ov;
static SRWLOCK g_ovLock = SRWLOCK_INIT;
static SRWLOCK g_ovCollectLock = SRWLOCK_INIT; // v2.3.0 overlay/session share OvCollect
static HWND g_ovHwnd = nullptr;
static HANDLE g_ovThread = nullptr;
static volatile bool g_ovStop = false;
static volatile long g_ovPingMs = -1;
// WMI cache filled by the main thread (RefreshStats / timer).
static volatile long g_ovFan = -1, g_ovVr = -1;
static volatile long g_ovCpuTemp = -1, g_ovGpuTemp = -1; // v2.5.0 firmware
static volatile long g_ovLimMode = -1, g_ovLimSpl = -1,
                     g_ovLimSppt = -1, g_ovLimFppt = -1;
static const UINT WM_OV_APPLY = WM_APP + 20;
static HWND g_hOvLayout[3] = {}; // v2.9.0: one control top/left/off, no enable checkbox
static HWND g_hOvBlock[OVB_COUNT] = {};
static HWND g_hOvInfo = nullptr;
static HWND g_hOvFsrc[3] = {}; // v2.5.1 frame source buttons
// g_hOvStyle[2] declared with the other control handles above

static OvCfg OvCfgCopy() {
    AcquireSRWLockShared(&g_ovLock);
    OvCfg c = g_ov;
    ReleaseSRWLockShared(&g_ovLock);
    return c;
}
static bool OvEmbeddedEnabled() { return OvCfgCopy().enabled; }
// v2.6.6: what is actually on screen. The Deck style is
// always a top bar, so a stored classic "left" must light
// the Top button while Deck is showing, not Left. Hidden
// stays hidden in both styles. The stored layout and
// classicLayout are untouched, so switching back to the
// classic style restores its own top/left exactly.
static int OvEffectiveLayout(const OvCfg& c) {
    if (c.layout == 2) return 2;
    if (c.style == 1) return 0;
    return c.layout == 1 ? 1 : 0;
}

static bool OvIniHasKey(const std::wstring& ini, const wchar_t* sec,
                        const wchar_t* key) {
    wchar_t buf[64] = {};
    return GetPrivateProfileStringW(sec, key, L"", buf, 64,
                                    ini.c_str()) > 0;
}
static COLORREF OvIniColor(const std::wstring& ini, const wchar_t* key,
                           COLORREF def) {
    wchar_t buf[32] = {};
    GetPrivateProfileStringW(L"colors", key, L"", buf, 32, ini.c_str());
    std::wstring v = buf;
    if (!v.empty() && v[0] == L'#') v = v.substr(1);
    if (v.size() == 6) {
        wchar_t* end = nullptr;
        long n = wcstol(v.c_str(), &end, 16);
        if (end && *end == 0)
            return RGB((n >> 16) & 255, (n >> 8) & 255, n & 255);
    }
    return def;
}
static void OvLoadConfig() {
    std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
    std::wstring ext = ExeDir() + L"\\overlay.ini";
    bool firstRun = !OvIniHasKey(ini, L"overlay", L"enabled");
    // Appearance/blocks source: own ini, or external overlay.ini
    // on first run (migration of the user's tuned v3.10 setup).
    std::wstring src = ini;
    if (firstRun && FileExistsW(ext)) {
        src = ext;
        Log("overlay: first run, importing appearance/blocks from overlay.ini");
    }
    OvCfg c;
    c.enabled = GetPrivateProfileIntW(L"overlay", L"enabled", 0,
                                      ini.c_str()) != 0;
    c.layout = (int)GetPrivateProfileIntW(L"overlay", L"layout", 0,
                                          ini.c_str());
    if (c.layout < 0 || c.layout > 2) c.layout = 0;
    // v2.9.0 migration: old ini had enabled + layout(top/left/
    // hidden) as two overlapping controls. Now one state:
    // top / left / off. enabled=0 or layout=2 both migrate to
    // off, preserving classicLayout for the way back; the
    // visible state does not change.
    if (c.layout == 2) {
        Log("overlay migration: old hidden layout -> off (enabled was %d)",
            c.enabled ? 1 : 0);
        c.enabled = false;
        c.layout = 0; // classicLayout below restores top/left
    }
    c.fontSize = (int)GetPrivateProfileIntW(L"overlay", L"font_size",
                                            c.fontSize, src.c_str());
    c.topOffset = (int)GetPrivateProfileIntW(L"overlay", L"top_offset",
                                             c.topOffset, src.c_str());
    c.opacity = (int)GetPrivateProfileIntW(L"overlay", L"opacity",
                                           c.opacity, src.c_str());
    c.labels = GetPrivateProfileIntW(L"overlay", L"labels", 1,
                                     src.c_str()) != 0;
    c.palette = (int)GetPrivateProfileIntW(L"overlay", L"palette", 0,
                                            ini.c_str());
    c.alerts = GetPrivateProfileIntW(L"overlay", L"alerts", 1,
                                      ini.c_str()) != 0;
    c.batTime = GetPrivateProfileIntW(L"overlay", L"bat_time", 1,
                                       ini.c_str()) != 0;
    c.frameSource = (int)GetPrivateProfileIntW(L"overlay",
                                                L"frame_source", 0,
                                                ini.c_str());
    if (c.frameSource < 0 || c.frameSource > 2) c.frameSource = 0;
    // v2.6.5: absent key in an existing ini = classic, the
    // look the user already has; never silently restyle.
    c.style = (int)GetPrivateProfileIntW(L"overlay", L"style", 0,
                                          ini.c_str());
    if (c.style < 0 || c.style > 1) c.style = 0;
    // v2.6.6: absent key (older ini) derives from the
    // stored layout; hidden derives top. Never restyle.
    c.classicLayout = (int)GetPrivateProfileIntW(
        L"overlay", L"classic_layout",
        c.layout == 1 ? 1 : 0, ini.c_str());
    if (c.classicLayout < 0 || c.classicLayout > 1)
        c.classicLayout = c.layout == 1 ? 1 : 0;
    if (c.palette < 0 || c.palette > 4) c.palette = 0;
    // v2.9.0: absent keys in an old ini get the new defaults
    // (plate on at 35%% transparency = the old 65%% density,
    // so light backgrounds are readable at once, outline
    // off); the user can turn the plate off to get the old
    // fully transparent look back. The slider is honest
    // transparency now (0%% = opaque plate, higher = more
    // see-through); the previous bg_density key migrates by
    // transparency = 100 - density, visual state unchanged.
    c.bgPlate = GetPrivateProfileIntW(L"overlay", L"bg_plate", 1,
                                      ini.c_str()) != 0;
    if (OvIniHasKey(ini, L"overlay", L"bg_transparency")) {
        c.bgTransparency = (int)GetPrivateProfileIntW(
            L"overlay", L"bg_transparency", 35, ini.c_str());
    } else if (OvIniHasKey(ini, L"overlay", L"bg_density")) {
        int density = (int)GetPrivateProfileIntW(
            L"overlay", L"bg_density", 65, ini.c_str());
        if (density < 10) density = 10;
        if (density > 100) density = 100;
        c.bgTransparency = 100 - density;
        Log("overlay migration: bg_density=%d -> bg_transparency=%d",
            density, c.bgTransparency);
    } else {
        c.bgTransparency = 35;
    }
    if (c.bgTransparency < 0) c.bgTransparency = 0;
    if (c.bgTransparency > 90) c.bgTransparency = 90;
    c.textOutline = GetPrivateProfileIntW(L"overlay",
                                          L"text_outline", 0,
                                          ini.c_str()) != 0;
    for (int i = 0; i < OVB_COUNT; i++) {
        wchar_t key[16];
        MultiByteToWideChar(CP_UTF8, 0, OV_BLOCK_KEYS[i], -1, key, 16);
        c.blocks[i] = GetPrivateProfileIntW(L"blocks", key, 1,
                                            src.c_str()) != 0;
    }
    c.colFps = OvIniColor(src, L"fps", c.colFps);
    c.colCpu = OvIniColor(src, L"cpu", c.colCpu);
    c.colGpu = OvIniColor(src, L"gpu", c.colGpu);
    c.colRam = OvIniColor(src, L"ram", c.colRam);
    c.colVram = OvIniColor(src, L"vram", c.colVram);
    c.colFan = OvIniColor(src, L"fan", c.colFan);
    c.colBat = OvIniColor(src, L"bat", c.colBat);
    c.colPwr = OvIniColor(src, L"pwr", c.colPwr);
    c.colLim = OvIniColor(src, L"lim", c.colLim);
    if (c.fontSize < 10) c.fontSize = 10;
    if (c.fontSize > 24) c.fontSize = 24;
    if (c.opacity < 60) c.opacity = 60;
    if (c.opacity > 255) c.opacity = 255;
    AcquireSRWLockExclusive(&g_ovLock);
    g_ov = c;
    ReleaseSRWLockExclusive(&g_ovLock);
    Log("overlay config enabled=%d layout=%d effLayout=%d classicLayout=%d style=%d font=%d offset=%d frame_source=%d bg_plate=%d bg_transparency=%d text_outline=%d",
        c.enabled ? 1 : 0, c.layout, OvEffectiveLayout(c),
        c.classicLayout, c.style, c.fontSize,
        c.topOffset, c.frameSource,
        c.bgPlate ? 1 : 0, c.bgTransparency,
        c.textOutline ? 1 : 0);
}
static void OvSaveConfig() {
    OvCfg c = OvCfgCopy();
    std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
    auto setInt = [&](const wchar_t* sec, const wchar_t* key, int v) {
        wchar_t b[32]; swprintf(b, 32, L"%d", v);
        WritePrivateProfileStringW(sec, key, b, ini.c_str());
    };
    setInt(L"overlay", L"enabled", c.enabled ? 1 : 0);
    setInt(L"overlay", L"layout", c.layout);
    setInt(L"overlay", L"font_size", c.fontSize);
    setInt(L"overlay", L"top_offset", c.topOffset);
    setInt(L"overlay", L"opacity", c.opacity);
    setInt(L"overlay", L"labels", c.labels ? 1 : 0);
    setInt(L"overlay", L"palette", c.palette);
    setInt(L"overlay", L"alerts", c.alerts ? 1 : 0);
    setInt(L"overlay", L"bat_time", c.batTime ? 1 : 0);
    setInt(L"overlay", L"frame_source", c.frameSource);
    setInt(L"overlay", L"style", c.style); // v2.6.5
    setInt(L"overlay", L"classic_layout", c.classicLayout); // v2.6.6
    setInt(L"overlay", L"bg_plate", c.bgPlate ? 1 : 0); // v2.9.0
    setInt(L"overlay", L"bg_transparency", c.bgTransparency); // v2.9.0
    setInt(L"overlay", L"text_outline", c.textOutline ? 1 : 0); // v2.9.0
    for (int i = 0; i < OVB_COUNT; i++) {
        wchar_t key[16];
        MultiByteToWideChar(CP_UTF8, 0, OV_BLOCK_KEYS[i], -1, key, 16);
        setInt(L"blocks", key, c.blocks[i] ? 1 : 0);
    }
    auto setColor = [&](const wchar_t* key, COLORREF col) {
        wchar_t b[16];
        swprintf(b, 16, L"%02X%02X%02X", GetRValue(col),
                 GetGValue(col), GetBValue(col));
        WritePrivateProfileStringW(L"colors", key, b, ini.c_str());
    };
    setColor(L"fps", c.colFps); setColor(L"cpu", c.colCpu);
    setColor(L"gpu", c.colGpu); setColor(L"ram", c.colRam);
    setColor(L"vram", c.colVram); setColor(L"fan", c.colFan);
    setColor(L"bat", c.colBat); setColor(L"pwr", c.colPwr);
    setColor(L"lim", c.colLim);
}

static std::wstring OvWiden(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
    return w;
}

// v2.5.3: overlay FPS/frametime only for a real foreground
// game. On the desktop the freshest frame process is a service
// window (WebView/browser/explorer), which showed FPS 2 /
// FT 410 ms. Reuse the sessions privacy filter (defined with
// the sessions code below): browsers, messengers, WebView,
// shell and system windows never count as the game.
static bool SessExeExcluded(const std::wstring& exe);
static std::wstring LowerW(std::wstring v);
static std::wstring ExeBaseName(const std::wstring& path);
static std::wstring OvPidExeName(DWORD pid) {
    if (!pid) return L"";
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,
                           FALSE, pid);
    if (!h) return L"";
    wchar_t buf[MAX_PATH] = {};
    DWORD n = MAX_PATH;
    std::wstring name;
    if (QueryFullProcessImageNameW(h, 0, buf, &n) && buf[0])
        name = ExeBaseName(buf);
    CloseHandle(h);
    return name;
}
static bool OvFramePidAllowed(DWORD pid) {
    if (!pid || pid == GetCurrentProcessId()) return false;
    std::wstring exe = OvPidExeName(pid);
    return !exe.empty() && !SessExeExcluded(exe);
}
// Last foreground game whose frames the overlay showed. Lets
// Alt-Tab to the desktop/browser keep the game's FPS while it
// still presents, without inventing FPS on a bare desktop.
static DWORD g_ovFramePid = 0;
static std::wstring g_ovFrameHiddenExe; // log-once state
static void OvFrameHiddenLog(const std::wstring& exe) {
    if (exe.empty() || exe == g_ovFrameHiddenExe) return;
    g_ovFrameHiddenExe = exe;
    Log("frames: overlay FPS hidden, foreground exe=%s is not a game (privacy filter)",
        ToUtf8(exe.c_str()).c_str());
}

// --- RTSS shared memory (FPS / frametime, from LunaOverlay) ---
static bool g_ovRtssOk = false;
static double g_ovFps = 0, g_ovFrametime = 0;
static bool OvReadRTSS() {
    HANDLE h = OpenFileMappingA(FILE_MAP_READ, FALSE, "RTSSSharedMemoryV2");
    if (!h) { g_ovRtssOk = false; return false; }
    const uint8_t* base = (const uint8_t*)MapViewOfFile(
        h, FILE_MAP_READ, 0, 0, 0);
    if (!base) { CloseHandle(h); g_ovRtssOk = false; return false; }
    auto u32 = [&](size_t off) {
        uint32_t v; memcpy(&v, base + off, 4); return v;
    };
    if (u32(0) != 0x52545353u) {
        UnmapViewOfFile(base); CloseHandle(h);
        g_ovRtssOk = false; return false;
    }
    uint32_t entrySize = u32(8), arrOff = u32(12), arrSize = u32(16);
    if (entrySize < 284 || arrSize > 4096) {
        UnmapViewOfFile(base); CloseHandle(h);
        g_ovRtssOk = false; return false;
    }
    DWORD fgPid = 0;
    HWND fg = GetForegroundWindow();
    if (fg) GetWindowThreadProcessId(fg, &fgPid);
    bool panelFg = !fg || fg == g_hwnd || IsChild(g_hwnd, fg);
    bool fgAllowed = !panelFg && OvFramePidAllowed(fgPid);
    double bestFps = 0, bestFt = 0;
    uint32_t bestTime1 = 0;
    DWORD bestPid = 0;
    bool found = false;
    DWORD now = GetTickCount();
    for (uint32_t i = 0; i < arrSize; i++) {
        const uint8_t* e = base + arrOff + (size_t)i * entrySize;
        uint32_t pid, time0, time1, frames, frameTime;
        memcpy(&pid, e, 4); memcpy(&time0, e + 268, 4);
        memcpy(&time1, e + 272, 4); memcpy(&frames, e + 276, 4);
        memcpy(&frameTime, e + 280, 4);
        if (!pid || frames == 0 || time1 <= time0) continue;
        if ((int32_t)(now - time1) > 2500) continue; // stale
        double fps = (double)frames * 1000.0 / (double)(time1 - time0);
        if (fps < 1 || fps > 1000) continue;
        double ft = frameTime > 0 ? frameTime / 1000.0 : 1000.0 / fps;
        if (ft < 0.1 || ft > 1000) ft = 1000.0 / fps;
        if (fgAllowed) {
            // Foreground game only; a background process never
            // substitutes for it.
            if (pid != fgPid) continue;
            bestFps = fps; bestFt = ft; bestPid = pid; found = true;
            break;
        }
        if (!panelFg && pid != g_ovFramePid) {
            // Desktop/browser foreground: only the game we were
            // just showing (Alt-Tab) may keep its FPS, and only
            // while its frames are fresh (checked above).
            continue;
        }
        if (!OvFramePidAllowed(pid)) continue;
        if (!found || time1 >= bestTime1) {
            bestFps = fps; bestFt = ft; bestTime1 = time1;
            bestPid = pid; found = true;
        }
    }
    if (found) {
        g_ovFramePid = bestPid;
        g_ovFrameHiddenExe.clear();
    } else if (!panelFg && !fgAllowed) {
        OvFrameHiddenLog(OvPidExeName(fgPid));
        g_ovFramePid = 0;
    } else if (fgAllowed) {
        g_ovFramePid = fgPid; // current game, frames may resume
    }
    UnmapViewOfFile(base); CloseHandle(h);
    g_ovRtssOk = true;
    g_ovFps = found ? bestFps : 0;
    g_ovFrametime = found ? bestFt : 0;
    return true;
}

// v2.4.4: FPS frames for one exact process. A session starts
// only on these frames and ends when they stop; stale RTSS
// entries (no new frame window for >2.5 s) do not count.
static bool RtssFramesForPid(DWORD wantPid, double* fpsOut,
                             double* ftOut) {
    if (fpsOut) *fpsOut = -1;
    if (ftOut) *ftOut = -1;
    if (!wantPid) return false;
    HANDLE h = OpenFileMappingA(FILE_MAP_READ, FALSE, "RTSSSharedMemoryV2");
    if (!h) return false;
    const uint8_t* base = (const uint8_t*)MapViewOfFile(h, FILE_MAP_READ, 0, 0, 0);
    if (!base) { CloseHandle(h); return false; }
    auto u32 = [&](size_t off) { uint32_t v; memcpy(&v, base + off, 4); return v; };
    bool ok = false;
    if (u32(0) == 0x52545353u) {
        uint32_t entrySize = u32(8), arrOff = u32(12), arrSize = u32(16);
        if (entrySize >= 284 && arrSize <= 4096) {
            DWORD now = GetTickCount();
            for (uint32_t i = 0; i < arrSize && !ok; i++) {
                const uint8_t* e = base + arrOff + (size_t)i * entrySize;
                uint32_t pid, time0, time1, frames, frameTime;
                memcpy(&pid, e, 4); memcpy(&time0, e + 268, 4);
                memcpy(&time1, e + 272, 4); memcpy(&frames, e + 276, 4);
                memcpy(&frameTime, e + 280, 4);
                if (pid != wantPid || frames == 0 || time1 <= time0) continue;
                if ((int32_t)(now - time1) > 2500) continue; // stale
                double fps = (double)frames * 1000.0 / (double)(time1 - time0);
                if (fps < 1 || fps > 1000) continue;
                double ft = frameTime > 0 ? frameTime / 1000.0 : 1000.0 / fps;
                if (ft < 0.1 || ft > 1000) ft = 1000.0 / fps;
                if (fpsOut) *fpsOut = fps;
                if (ftOut) *ftOut = ft;
                ok = true;
            }
        }
    }
    UnmapViewOfFile(base); CloseHandle(h);
    return ok;
}


// --- v2.5.1 built-in frame capture (ETW, PresentMon mechanism) ---
// Proven on the user's Legion Go by FrameDiag v0.1 (2026-12-29):
// DXGI/D3D9 Present events give Path of Exile avg 44.5 FPS vs
// RTSS 44-47, frame time 21-22 ms. Provider GUIDs and event ids
// from Intel PresentMon open source (MIT). Only the two Present
// providers are enabled (no DxgKrnl verbose stream), so load is
// minimal. ETW delivers events in batches, so FPS/frametime are
// computed from event timestamps over a sliding window anchored
// at the latest frame, not from wall-clock counts per second
// (that gave 7/88 spikes in the diagnostic).
static const GUID GUID_ETW_DXGI = {0xca11c036,0x0102,0x4a2d,
    {0xa6,0xad,0xf0,0x3c,0xfe,0xd5,0xd3,0xc9}};
static const GUID GUID_ETW_D3D9 = {0x783aca0a,0x790e,0x4d7f,
    {0x84,0x51,0xaa,0x85,0x05,0x11,0xc6,0xb9}};
struct FrameProc { std::deque<int64_t> ts; }; // QPC frame stamps
static SRWLOCK g_frameLock = SRWLOCK_INIT;
static std::map<DWORD, FrameProc> g_frameProcs;
static int64_t g_frameQpcFreq = 1;
static volatile long g_frameEtwOk = 0;    // session running
static volatile long g_frameEtwTried = 0; // start attempted
static ULONGLONG g_frameRetryAt = 0;
static TRACEHANDLE g_frameSession = 0;
static TRACEHANDLE g_frameConsumer = (TRACEHANDLE)INVALID_HANDLE_VALUE;
static HANDLE g_frameThread = nullptr;
static bool g_frameFirstLogged = false;
static std::string FrameExeNameA(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,
                           FALSE, pid);
    if (!h) return "?";
    char buf[MAX_PATH] = {}; DWORD sz = MAX_PATH;
    std::string r = "?";
    if (QueryFullProcessImageNameA(h, 0, buf, &sz)) {
        const char* sl = strrchr(buf, '\\');
        r = sl ? sl + 1 : buf;
    }
    CloseHandle(h);
    return r;
}
static void WINAPI FrameOnEvent(PEVENT_RECORD rec) {
    const GUID& p = rec->EventHeader.ProviderId;
    int id = rec->EventHeader.EventDescriptor.Id;
    bool present = (IsEqualGUID(p, GUID_ETW_DXGI) &&
                    (id == 42 || id == 55)) ||   // Present/MPO start
                   (IsEqualGUID(p, GUID_ETW_D3D9) && id == 1);
    if (!present) return;
    DWORD pid = rec->EventHeader.ProcessId;
    if (!pid || pid == GetCurrentProcessId()) return;
    int64_t ts = rec->EventHeader.TimeStamp.QuadPart;
    bool first = false;
    AcquireSRWLockExclusive(&g_frameLock);
    FrameProc& fp = g_frameProcs[pid];
    if (fp.ts.empty() || ts > fp.ts.back()) fp.ts.push_back(ts);
    // Keep ~3 s of stamps; prune stale processes occasionally.
    int64_t cutoff = ts - 3 * g_frameQpcFreq;
    while (fp.ts.size() > 2 && fp.ts.front() < cutoff)
        fp.ts.pop_front();
    if (g_frameProcs.size() > 64) {
        for (auto it = g_frameProcs.begin();
             it != g_frameProcs.end();) {
            if (it->first != pid &&
                (it->second.ts.empty() ||
                 it->second.ts.back() < cutoff))
                it = g_frameProcs.erase(it);
            else ++it;
        }
    }
    if (!g_frameFirstLogged) { g_frameFirstLogged = true; first = true; }
    ReleaseSRWLockExclusive(&g_frameLock);
    if (first)
        Log("frames etw: first process with frames pid=%lu exe=%s",
            pid, FrameExeNameA(pid).c_str());
}
static DWORD WINAPI FrameTraceThread(LPVOID) {
    ULONG r = ProcessTrace(&g_frameConsumer, 1, nullptr, nullptr);
    Log("frames etw: ProcessTrace returned %lu", r);
    InterlockedExchange(&g_frameEtwOk, 0);
    return 0;
}
// Start the ETW session on demand (overlay FPS blocks or session
// recording with own/auto frame source). Retry at most every
// 30 s after a failure; every status is logged with its code.
static bool FrameCaptureEnsure() {
    if (g_frameEtwOk) return true;
    ULONGLONG now = GetTickCount64();
    if (g_frameEtwTried && now < g_frameRetryAt) return false;
    InterlockedExchange(&g_frameEtwTried, 1);
    g_frameRetryAt = now + 30000;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    if (f.QuadPart > 0) g_frameQpcFreq = f.QuadPart;
    static const wchar_t* kSession = L"LunaControlFrames";
    struct Props : EVENT_TRACE_PROPERTIES { wchar_t name[64]; };
    Props props = {};
    auto initProps = [&]() {
        memset(&props, 0, sizeof(props));
        props.Wnode.BufferSize = sizeof(props);
        props.Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        props.Wnode.ClientContext = 1; // QPC timestamps
        props.LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
        props.LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
    };
    initProps();
    TRACEHANDLE session = 0;
    ULONG st = StartTraceW(&session, kSession, &props);
    if (st == ERROR_ALREADY_EXISTS) {
        Log("frames etw: session already exists, stopping stale");
        ControlTraceW(0, kSession, &props, EVENT_TRACE_CONTROL_STOP);
        initProps();
        st = StartTraceW(&session, kSession, &props);
    }
    Log("frames etw: StartTrace status=%lu", st);
    if (st != ERROR_SUCCESS) return false;
    struct Prov { const GUID* guid; const char* name; };
    Prov provs[] = {{&GUID_ETW_DXGI, "Microsoft-Windows-DXGI"},
                    {&GUID_ETW_D3D9, "Microsoft-Windows-D3D9"}};
    bool anyOk = false;
    for (auto& pr : provs) {
        ENABLE_TRACE_PARAMETERS ep = {};
        ep.Version = ENABLE_TRACE_PARAMETERS_VERSION_2;
        ULONG r = EnableTraceEx2(session, pr.guid,
            EVENT_CONTROL_CODE_ENABLE_PROVIDER, TRACE_LEVEL_VERBOSE,
            0xFFFFFFFFFFFFFFFFull, 0, 0, &ep);
        Log("frames etw: EnableTraceEx2 %s status=%lu", pr.name, r);
        if (r == ERROR_SUCCESS) anyOk = true;
    }
    if (!anyOk) {
        ControlTraceW(session, nullptr, &props,
                      EVENT_TRACE_CONTROL_STOP);
        return false;
    }
    EVENT_TRACE_LOGFILEW logfile = {};
    logfile.LoggerName = const_cast<wchar_t*>(kSession);
    logfile.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME |
                               PROCESS_TRACE_MODE_EVENT_RECORD;
    logfile.EventRecordCallback = FrameOnEvent;
    TRACEHANDLE consumer = OpenTraceW(&logfile);
    if (consumer == (TRACEHANDLE)INVALID_HANDLE_VALUE) {
        Log("frames etw: OpenTrace failed err=%lu", GetLastError());
        ControlTraceW(session, nullptr, &props,
                      EVENT_TRACE_CONTROL_STOP);
        return false;
    }
    g_frameSession = session;
    g_frameConsumer = consumer;
    g_frameThread = CreateThread(nullptr, 0, FrameTraceThread,
                                 nullptr, 0, nullptr);
    if (!g_frameThread) {
        Log("frames etw: CreateThread failed err=%lu",
            GetLastError());
        CloseTrace(consumer);
        ControlTraceW(session, nullptr, &props,
                      EVENT_TRACE_CONTROL_STOP);
        g_frameConsumer = (TRACEHANDLE)INVALID_HANDLE_VALUE;
        return false;
    }
    InterlockedExchange(&g_frameEtwOk, 1);
    Log("frames etw: capture running (DXGI+D3D9 Present only)");
    return true;
}
static void FrameCaptureStop(const char* why) {
    if (!g_frameEtwOk && !g_frameThread) return;
    struct Props : EVENT_TRACE_PROPERTIES { wchar_t name[64]; };
    Props props = {};
    props.Wnode.BufferSize = sizeof(props);
    props.LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
    if (g_frameSession)
        ControlTraceW(g_frameSession, nullptr, &props,
                      EVENT_TRACE_CONTROL_STOP);
    if (g_frameThread) {
        WaitForSingleObject(g_frameThread, 3000);
        CloseHandle(g_frameThread);
        g_frameThread = nullptr;
    }
    if (g_frameConsumer != (TRACEHANDLE)INVALID_HANDLE_VALUE) {
        CloseTrace(g_frameConsumer);
        g_frameConsumer = (TRACEHANDLE)INVALID_HANDLE_VALUE;
    }
    g_frameSession = 0;
    InterlockedExchange(&g_frameEtwOk, 0);
    InterlockedExchange(&g_frameEtwTried, 0);
    AcquireSRWLockExclusive(&g_frameLock);
    g_frameProcs.clear();
    g_frameFirstLogged = false;
    ReleaseSRWLockExclusive(&g_frameLock);
    Log("frames etw: capture stopped (%s)", why);
}
// Fresh frames for one exact process from the built-in capture.
// Same freshness rule as RTSS: latest frame no older than 2.5 s.
// FPS/frametime from event timestamps over the last ~1 s of
// frame time anchored at the latest frame (batch-proof).
static bool EtwFramesForPid(DWORD wantPid, double* fpsOut,
                            double* ftOut) {
    if (fpsOut) *fpsOut = -1;
    if (ftOut) *ftOut = -1;
    if (!wantPid || !FrameCaptureEnsure()) return false;
    LARGE_INTEGER nowQ; QueryPerformanceCounter(&nowQ);
    bool ok = false;
    AcquireSRWLockShared(&g_frameLock);
    auto it = g_frameProcs.find(wantPid);
    if (it != g_frameProcs.end() && it->second.ts.size() >= 2) {
        const std::deque<int64_t>& ts = it->second.ts;
        int64_t last = ts.back();
        double ageSec = (double)(nowQ.QuadPart - last) /
                        (double)g_frameQpcFreq;
        if (ageSec <= 2.5) {
            int64_t winStart = last - g_frameQpcFreq; // 1 s
            size_t i = ts.size() - 1;
            while (i > 0 && ts[i - 1] >= winStart) i--;
            size_t n = ts.size() - i;
            double span = (double)(last - ts[i]) /
                          (double)g_frameQpcFreq;
            if (n >= 2 && span > 0.05) {
                double fps = (double)(n - 1) / span;
                if (fps >= 1 && fps <= 1000) {
                    // Frame time: mean interval over last ~0.5 s.
                    int64_t ftStart = last - g_frameQpcFreq / 2;
                    size_t j = ts.size() - 1;
                    while (j > 0 && ts[j - 1] >= ftStart) j--;
                    double ftSpan = (double)(last - ts[j]) /
                                    (double)g_frameQpcFreq;
                    size_t fn = ts.size() - j;
                    double ft = fn >= 2 && ftSpan > 0
                        ? ftSpan * 1000.0 / (double)(fn - 1)
                        : 1000.0 / fps;
                    if (ft < 0.1 || ft > 1000) ft = 1000.0 / fps;
                    if (fpsOut) *fpsOut = fps;
                    if (ftOut) *ftOut = ft;
                    ok = true;
                }
            }
        }
    }
    ReleaseSRWLockShared(&g_frameLock);
    return ok;
}
// Frame source dispatch (v2.5.1): 0 own ETW, 1 RTSS, 2 auto
// (own if ETW is alive, else RTSS). RTSS stays available.
static int g_ovFrameEff = 0; // effective: 0 own, 1 RTSS
static bool FramesForPid(DWORD pid, double* fpsOut, double* ftOut) {
    int src = OvCfgCopy().frameSource;
    if (src == 1) {
        g_ovFrameEff = 1;
        return RtssFramesForPid(pid, fpsOut, ftOut);
    }
    if (src == 2 && !FrameCaptureEnsure()) {
        if (g_ovFrameEff != 1)
            Log("frames: auto source, ETW unavailable, falling back to RTSS");
        g_ovFrameEff = 1;
        return RtssFramesForPid(pid, fpsOut, ftOut);
    }
    g_ovFrameEff = 0;
    return EtwFramesForPid(pid, fpsOut, ftOut);
}

// --- ping (ICMP 8.8.8.8, only while overlay+ping block on) ---
static DWORD WINAPI OvPingThread(LPVOID) {
    HANDLE icmp = IcmpCreateFile();
    if (icmp == INVALID_HANDLE_VALUE) return 0;
    unsigned long addr = inet_addr("8.8.8.8");
    char sendBuf[32] = "lunacontrol-overlay";
    char replyBuf[sizeof(ICMP_ECHO_REPLY) + sizeof(sendBuf) + 8];
    while (!g_ovStop) {
        OvCfg c = OvCfgCopy();
        if (!c.enabled || !c.blocks[OVB_PING] || c.layout == 2) {
            g_ovPingMs = -1;
            Sleep(1000);
            continue;
        }
        DWORD n = IcmpSendEcho(icmp, addr, sendBuf, sizeof(sendBuf),
                               nullptr, replyBuf, sizeof(replyBuf), 1000);
        if (n > 0) {
            ICMP_ECHO_REPLY* r = (ICMP_ECHO_REPLY*)replyBuf;
            g_ovPingMs = r->Status == 0 ? (long)r->RoundTripTime : -1;
        } else g_ovPingMs = -1;
        Sleep(2000);
    }
    IcmpCloseHandle(icmp);
    return 0;
}


// --- v2.5.0 built-in sensors: AMD ADLX + Windows PDH ---
// Proven on the user's Legion Go by SensorDiag v0.1
// (2026-12-29): ADLX initializes, GPU usage/clock/temp/power/
// VRAM are live; PDH counters give CPU load/frequency and GPU
// engine/memory as fallback. DXGI usage is always 0 on this
// iGPU, so it is not used. ADLX vtable layouts from the open
// ADLX SDK v1.0 definitions (as in SensorDiag / ggml).
typedef int32_t ADLX_RESULT;
typedef uint32_t adlx_uint; typedef int32_t adlx_int;
typedef int64_t adlx_int64; typedef double adlx_double;
typedef long adlx_long; typedef uint8_t adlx_bool;
struct IADLXSystem; struct IADLXGPUList; struct IADLXGPU;
struct IADLXPerf; struct IADLXMetrics;
struct IADLX3DSettingsServices;
struct IADLX3DRadeonSuperResolution;
struct IADLX3DImageSharpening;
struct ADLX_IntRange { adlx_int minValue; adlx_int maxValue; adlx_int step; };
struct IADLXSystemVtbl {
    void* GetHybridGraphicsType;
    ADLX_RESULT (__stdcall* GetGPUs)(IADLXSystem*, IADLXGPUList**);
    void* QueryInterface; void* GetDisplaysServices; void* GetDesktopsServices;
    void* GetGPUsChangedHandling; void* EnableLog;
    ADLX_RESULT (__stdcall* Get3DSettingsServices)(IADLXSystem*, IADLX3DSettingsServices**);
    void* GetGPUTuningServices;
    ADLX_RESULT (__stdcall* GetPerformanceMonitoringServices)(IADLXSystem*, IADLXPerf**);
    void* TotalSystemRAM; void* GetI2C;
};
struct IADLXSystem { const IADLXSystemVtbl* pVtbl; };
struct IADLXGPUVtbl {
    void* Acquire;
    adlx_long (__stdcall* Release)(IADLXGPU*);
    void* QueryInterface;
    void* VendorId; void* ASICFamilyType; void* Type; void* IsExternal;
    ADLX_RESULT (__stdcall* Name)(IADLXGPU*, const char**);
    void* DriverPath; void* PNPString; void* HasDesktops;
    ADLX_RESULT (__stdcall* TotalVRAM)(IADLXGPU*, adlx_uint*);
    void* rest[7];
};
struct IADLXGPU { const IADLXGPUVtbl* pVtbl; };
struct IADLXGPUListVtbl {
    void* Acquire;
    adlx_long (__stdcall* Release)(IADLXGPUList*);
    void* QueryInterface;
    adlx_uint (__stdcall* Size)(IADLXGPUList*);
    void* Empty;
    adlx_uint (__stdcall* Begin)(IADLXGPUList*);
    adlx_uint (__stdcall* End)(IADLXGPUList*);
    void* At; void* Clear; void* Remove_Back; void* Add_Back;
    ADLX_RESULT (__stdcall* At_GPUList)(IADLXGPUList*, adlx_uint, IADLXGPU**);
    void* Add_Back_GPUList;
};
struct IADLXGPUList { const IADLXGPUListVtbl* pVtbl; };
struct IADLXPerfVtbl {
    void* Acquire;
    adlx_long (__stdcall* Release)(IADLXPerf*);
    void* QueryInterface;
    void* GetSamplingIntervalRange; void* SetSamplingInterval;
    void* GetSamplingInterval; void* GetMaxHistoryRange; void* SetMaxHistory;
    void* GetMaxHistory; void* ClearHistory; void* GetCurrentHistorySize;
    void* StartTracking; void* StopTracking; void* GetAllMetricsHistory;
    void* GetGPUMetricsHistory; void* GetSystemMetricsHistory;
    void* GetFPSHistory; void* GetCurrentAllMetrics;
    ADLX_RESULT (__stdcall* GetCurrentGPUMetrics)(IADLXPerf*, IADLXGPU*, IADLXMetrics**);
    void* rest[4];
};
struct IADLXPerf { const IADLXPerfVtbl* pVtbl; };
struct IADLXMetricsVtbl {
    void* Acquire;
    adlx_long (__stdcall* Release)(IADLXMetrics*);
    void* QueryInterface;
    ADLX_RESULT (__stdcall* TimeStamp)(IADLXMetrics*, adlx_int64*);
    ADLX_RESULT (__stdcall* GPUUsage)(IADLXMetrics*, adlx_double*);
    ADLX_RESULT (__stdcall* GPUClockSpeed)(IADLXMetrics*, adlx_int*);
    ADLX_RESULT (__stdcall* GPUVRAMClockSpeed)(IADLXMetrics*, adlx_int*);
    ADLX_RESULT (__stdcall* GPUTemperature)(IADLXMetrics*, adlx_double*);
    ADLX_RESULT (__stdcall* GPUHotspotTemperature)(IADLXMetrics*, adlx_double*);
    ADLX_RESULT (__stdcall* GPUPower)(IADLXMetrics*, adlx_double*);
    ADLX_RESULT (__stdcall* GPUTotalBoardPower)(IADLXMetrics*, adlx_double*);
    ADLX_RESULT (__stdcall* GPUFanSpeed)(IADLXMetrics*, adlx_int*);
    ADLX_RESULT (__stdcall* GPUVRAM)(IADLXMetrics*, adlx_int*);
    ADLX_RESULT (__stdcall* GPUVoltage)(IADLXMetrics*, adlx_int*);
};
struct IADLXMetrics { const IADLXMetricsVtbl* pVtbl; };
// v2.9.0 RSR/RIS: vtable layouts verified against the official
// ADLX SDK I3DSettings.h in the read-only diagnostic that ran
// on the user's Legion Go 2026-12-31. GetRadeonSuperResolution
// takes no GPU, GetImageSharpening takes the GPU; in the RSR
// vtable SetEnabled sits between IsEnabled and
// GetSharpnessRange.
struct IADLX3DSettingsServicesVtbl {
    void* Acquire;
    adlx_long (__stdcall* Release)(IADLX3DSettingsServices*);
    void* QueryInterface;
    void* GetAntiLag; void* GetChill; void* GetBoost;
    ADLX_RESULT (__stdcall* GetImageSharpening)(
        IADLX3DSettingsServices*, IADLXGPU*, IADLX3DImageSharpening**);
    void* GetEnhancedSync; void* GetWaitForVerticalRefresh;
    void* GetFrameRateTargetControl; void* GetAntiAliasing;
    void* GetMorphologicalAntiAliasing; void* GetAnisotropicFiltering;
    void* GetTessellation;
    ADLX_RESULT (__stdcall* GetRadeonSuperResolution)(
        IADLX3DSettingsServices*, IADLX3DRadeonSuperResolution**);
    void* GetResetShaderCache; void* Get3DSettingsChangedHandling;
};
struct IADLX3DSettingsServices { const IADLX3DSettingsServicesVtbl* pVtbl; };
struct IADLX3DRadeonSuperResolutionVtbl {
    void* Acquire;
    adlx_long (__stdcall* Release)(IADLX3DRadeonSuperResolution*);
    void* QueryInterface;
    ADLX_RESULT (__stdcall* IsSupported)(IADLX3DRadeonSuperResolution*, adlx_bool*);
    ADLX_RESULT (__stdcall* IsEnabled)(IADLX3DRadeonSuperResolution*, adlx_bool*);
    ADLX_RESULT (__stdcall* SetEnabled)(IADLX3DRadeonSuperResolution*, adlx_bool);
    ADLX_RESULT (__stdcall* GetSharpnessRange)(IADLX3DRadeonSuperResolution*, ADLX_IntRange*);
    ADLX_RESULT (__stdcall* GetSharpness)(IADLX3DRadeonSuperResolution*, adlx_int*);
    ADLX_RESULT (__stdcall* SetSharpness)(IADLX3DRadeonSuperResolution*, adlx_int);
};
struct IADLX3DRadeonSuperResolution { const IADLX3DRadeonSuperResolutionVtbl* pVtbl; };
struct IADLX3DImageSharpeningVtbl {
    void* Acquire;
    adlx_long (__stdcall* Release)(IADLX3DImageSharpening*);
    void* QueryInterface;
    ADLX_RESULT (__stdcall* IsSupported)(IADLX3DImageSharpening*, adlx_bool*);
    ADLX_RESULT (__stdcall* IsEnabled)(IADLX3DImageSharpening*, adlx_bool*);
    ADLX_RESULT (__stdcall* GetSharpnessRange)(IADLX3DImageSharpening*, ADLX_IntRange*);
    ADLX_RESULT (__stdcall* GetSharpness)(IADLX3DImageSharpening*, adlx_int*);
    ADLX_RESULT (__stdcall* SetEnabled)(IADLX3DImageSharpening*, adlx_bool);
    ADLX_RESULT (__stdcall* SetSharpness)(IADLX3DImageSharpening*, adlx_int);
};
struct IADLX3DImageSharpening { const IADLX3DImageSharpeningVtbl* pVtbl; };
typedef ADLX_RESULT (*PFN_ADLXInit)(uint64_t, IADLXSystem**);
typedef ADLX_RESULT (*PFN_ADLXVer)(const char**);

static bool g_adlxOk = false, g_adlxTried = false;
static ULONGLONG g_adlxRetryAt = 0;
static IADLXPerf* g_adlxPerf = nullptr;
static IADLXGPU* g_adlxGpu = nullptr;
static IADLXSystem* g_adlxSys = nullptr; // v2.9.0 RSR/RIS
static double g_adlxVramTotalMb = -1;
static bool AdlxInit() {
    if (g_adlxOk) return true;
    ULONGLONG now = GetTickCount64();
    if (g_adlxTried && now < g_adlxRetryAt) return false;
    g_adlxTried = true;
    g_adlxRetryAt = now + 30000; // retry at most every 30 s
    wchar_t sysDir[MAX_PATH] = {};
    GetSystemDirectoryW(sysDir, MAX_PATH);
    std::wstring dll = std::wstring(sysDir) + L"\\amdadlx64.dll";
    HMODULE h = LoadLibraryW(dll.c_str());
    if (!h) {
        Log("adlx: LoadLibrary amdadlx64.dll failed err=%lu",
            GetLastError());
        return false;
    }
    auto pInit = (PFN_ADLXInit)GetProcAddress(h, "ADLXInitialize");
    auto pInitIncomp = (PFN_ADLXInit)GetProcAddress(
        h, "ADLXInitializeWithIncompatibleDriver");
    auto pVer = (PFN_ADLXVer)GetProcAddress(h, "ADLXQueryVersion");
    const char* ver = nullptr;
    if (pVer) pVer(&ver);
    if (!pInit) {
        Log("adlx: no ADLXInitialize export (version=%s)",
            ver ? ver : "?");
        return false;
    }
    const uint64_t fullVer =
        ((uint64_t)1 << 48) | ((uint64_t)5 << 16) | 30; // 1.0.5.30
    IADLXSystem* sys = nullptr;
    ADLX_RESULT r = pInit(fullVer, &sys);
    Log("adlx: ADLXInitialize result=%d version=%s", r,
        ver ? ver : "?");
    if ((r != 0 || !sys) && pInitIncomp) {
        r = pInitIncomp(fullVer, &sys);
        Log("adlx: ADLXInitializeWithIncompatibleDriver result=%d", r);
    }
    if (r != 0 || !sys) return false;
    IADLXGPUList* gpus = nullptr;
    ADLX_RESULT rg = sys->pVtbl->GetGPUs(sys, &gpus);
    IADLXPerf* perf = nullptr;
    ADLX_RESULT rp = sys->pVtbl->GetPerformanceMonitoringServices(
        sys, &perf);
    Log("adlx: GetGPUs result=%d GetPerformanceMonitoringServices result=%d",
        rg, rp);
    if (rg != 0 || !gpus || rp != 0 || !perf) return false;
    adlx_uint begin = gpus->pVtbl->Begin(gpus);
    adlx_uint end = gpus->pVtbl->End(gpus);
    IADLXGPU* gpu = nullptr;
    if (begin != end)
        gpus->pVtbl->At_GPUList(gpus, begin, &gpu);
    if (!gpu) {
        Log("adlx: GPU list empty begin=%u end=%u", begin, end);
        return false;
    }
    const char* name = nullptr;
    gpu->pVtbl->Name(gpu, &name);
    adlx_uint totalVram = 0;
    if (gpu->pVtbl->TotalVRAM(gpu, &totalVram) == 0 && totalVram > 0)
        g_adlxVramTotalMb = (double)totalVram;
    g_adlxPerf = perf;
    g_adlxGpu = gpu;
    g_adlxSys = sys; // v2.9.0 RSR/RIS
    g_adlxOk = true;
    Log("adlx: ready gpu=%s vramTotal=%.0f MB",
        name ? name : "?", g_adlxVramTotalMb);
    return true;
}


// Die temperature from ADLX for the panel header; -1 when
// the driver does not expose it (Aul's system returns -1).
static double AdlxReadGpuTemp() {
    if (!AdlxInit() || !g_adlxPerf || !g_adlxGpu) return -1;
    IADLXMetrics* met = nullptr;
    if (g_adlxPerf->pVtbl->GetCurrentGPUMetrics(
            g_adlxPerf, g_adlxGpu, &met) != 0 || !met)
        return -1;
    adlx_double d = -1;
    ADLX_RESULT r = met->pVtbl->GPUTemperature(met, &d);
    met->pVtbl->Release(met);
    return (r == 0 && d > 0) ? d : -1;
}

// ---- v2.9.0: RSR / RIS via ADLX 3D settings ----
// Driver is the source of truth: state is read back after
// every change and on panel open, never saved to ini and
// never reapplied at startup. Proven on the user's Legion Go
// by the read-only diagnostic 2026-12-31: without GPU Scaling
// every RSR query returns ADLX_FAIL; with it RSR supported,
// sharpness 0..100 step 1; RIS supported, 10..100 step 10.
// Ranges below always come from GetSharpnessRange, not
// hardcoded. RSR/RIS may be mutually exclusive in the
// driver, so both states are re-read after any change.
struct GfxFeature {
    bool supported = false, enabled = false;
    int sharpness = 0, rangeMin = 0, rangeMax = 100, rangeStep = 1;
    ADLX_RESULT rSupported = -1, rEnabled = -1, rRange = -1, rSharp = -1;
};
static GfxFeature g_rsrState, g_risState;
static int GfxSnapSharpness(const GfxFeature& f, int v) {
    int step = f.rangeStep > 0 ? f.rangeStep : 1;
    if (v < f.rangeMin) v = f.rangeMin;
    if (v > f.rangeMax) v = f.rangeMax;
    int snapped = f.rangeMin +
        ((v - f.rangeMin + step / 2) / step) * step;
    if (snapped > f.rangeMax) snapped = f.rangeMax;
    return snapped;
}
// Acquire fresh interfaces each time: GPU Scaling can be
// toggled in Adrenalin while LunaControl runs, and a cached
// RSR interface from the unsupported state must not stick.
static bool GfxReadBoth(const char* why) {
    GfxFeature rsr, ris;
    if (!AdlxInit() || !g_adlxSys || !g_adlxGpu) {
        Log("gfx rsr/ris read (%s): ADLX unavailable", why);
        g_rsrState = rsr; g_risState = ris;
        return false;
    }
    IADLX3DSettingsServices* svc = nullptr;
    ADLX_RESULT rSvc = g_adlxSys->pVtbl->Get3DSettingsServices(
        g_adlxSys, &svc);
    if (rSvc != 0 || !svc) {
        Log("gfx rsr/ris read (%s): Get3DSettingsServices result=%d",
            why, (int)rSvc);
        g_rsrState = rsr; g_risState = ris;
        return false;
    }
    IADLX3DRadeonSuperResolution* rsrIf = nullptr;
    ADLX_RESULT rGetRsr = svc->pVtbl->GetRadeonSuperResolution(svc, &rsrIf);
    if (rGetRsr == 0 && rsrIf) {
        adlx_bool sup = 0, en = 0;
        ADLX_IntRange range{}; adlx_int sharp = 0;
        rsr.rSupported = rsrIf->pVtbl->IsSupported(rsrIf, &sup);
        rsr.rEnabled = rsrIf->pVtbl->IsEnabled(rsrIf, &en);
        rsr.rRange = rsrIf->pVtbl->GetSharpnessRange(rsrIf, &range);
        rsr.rSharp = rsrIf->pVtbl->GetSharpness(rsrIf, &sharp);
        rsr.supported = rsr.rSupported == 0 && sup != 0;
        rsr.enabled = rsr.rEnabled == 0 && en != 0;
        if (rsr.rRange == 0 && range.maxValue > range.minValue) {
            rsr.rangeMin = range.minValue;
            rsr.rangeMax = range.maxValue;
            rsr.rangeStep = range.step > 0 ? range.step : 1;
        }
        if (rsr.rSharp == 0) rsr.sharpness = sharp;
        rsrIf->pVtbl->Release(rsrIf);
    }
    IADLX3DImageSharpening* risIf = nullptr;
    ADLX_RESULT rGetRis = svc->pVtbl->GetImageSharpening(
        svc, g_adlxGpu, &risIf);
    if (rGetRis == 0 && risIf) {
        adlx_bool sup = 0, en = 0;
        ADLX_IntRange range{}; adlx_int sharp = 0;
        ris.rSupported = risIf->pVtbl->IsSupported(risIf, &sup);
        ris.rEnabled = risIf->pVtbl->IsEnabled(risIf, &en);
        ris.rRange = risIf->pVtbl->GetSharpnessRange(risIf, &range);
        ris.rSharp = risIf->pVtbl->GetSharpness(risIf, &sharp);
        ris.supported = ris.rSupported == 0 && sup != 0;
        ris.enabled = ris.rEnabled == 0 && en != 0;
        if (ris.rRange == 0 && range.maxValue > range.minValue) {
            ris.rangeMin = range.minValue;
            ris.rangeMax = range.maxValue;
            ris.rangeStep = range.step > 0 ? range.step : 1;
        }
        if (ris.rSharp == 0) ris.sharpness = sharp;
        risIf->pVtbl->Release(risIf);
    }
    svc->pVtbl->Release(svc);
    g_rsrState = rsr; g_risState = ris;
    Log("gfx readback (%s): rsr get=%d sup=%d/%d en=%d/%d range=%d %d..%d step %d sharp=%d/%d | ris get=%d sup=%d/%d en=%d/%d range=%d %d..%d step %d sharp=%d/%d",
        why, (int)rGetRsr, (int)rsr.rSupported, rsr.supported ? 1 : 0,
        (int)rsr.rEnabled, rsr.enabled ? 1 : 0, (int)rsr.rRange,
        rsr.rangeMin, rsr.rangeMax, rsr.rangeStep,
        (int)rsr.rSharp, rsr.sharpness,
        (int)rGetRis, (int)ris.rSupported, ris.supported ? 1 : 0,
        (int)ris.rEnabled, ris.enabled ? 1 : 0, (int)ris.rRange,
        ris.rangeMin, ris.rangeMax, ris.rangeStep,
        (int)ris.rSharp, ris.sharpness);
    return true;
}
static void GfxSyncUi() {
    auto sync = [](HWND chk, HWND slider, HWND val, HWND hint,
                   const GfxFeature& f, const wchar_t* hintText) {
        if (!chk) return;
        SendMessageW(chk, BM_SETCHECK,
                     f.enabled ? BST_CHECKED : BST_UNCHECKED, 0);
        EnableWindow(chk, f.supported);
        if (slider) {
            SendMessageW(slider, TBM_SETRANGE, TRUE,
                         MAKELPARAM(f.rangeMin, f.rangeMax));
            SendMessageW(slider, TBM_SETLINESIZE, 0, f.rangeStep);
            SendMessageW(slider, TBM_SETPAGESIZE, 0, f.rangeStep);
            SendMessageW(slider, TBM_SETPOS, TRUE, f.sharpness);
            EnableWindow(slider, f.supported);
        }
        if (val) {
            wchar_t b[16];
            if (f.supported) swprintf(b, 16, L"%d", f.sharpness);
            else swprintf(b, 16, L"--");
            SetWindowTextW(val, b);
        }
        if (hint) SetWindowTextW(hint, hintText);
    };
    // Permanent hint under RSR only (kraskpk feedback): RSR
    // needs GPU Scaling, RIS works without it, so no such
    // hint under RIS. Unsupported RSR still shows the
    // stronger "enable" wording and disabled controls.
    // Test 2027-01-01 (Alexander, Witcher 3, verified):
    // panel RSR is the global driver setting and a
    // per-game Adrenalin profile overrides it; exclusive
    // fullscreen minimises the game when the panel opens;
    // borderless profile RSR flickers sharp/blurry, so
    // the hint names the game's built-in FSR in
    // borderless mode as the reliable panel-over-game
    // route.
    sync(g_hRsrEnable, g_hRsrSharp, g_hRsrVal, g_hRsrHint, g_rsrState,
         g_rsrState.supported
             ? T(L"Для RSR нужен GPU Scaling в AMD Adrenalin. RSR из панели глобальный: профиль игры («Компьютерные игры») перекрывает его. В exclusive fullscreen игра сворачивается при открытии панели.")
             : T(L"Откройте AMD Adrenalin и включите GPU Scaling. RSR из панели глобальный: профиль игры («Компьютерные игры») перекрывает его. В exclusive fullscreen игра сворачивается при открытии панели."));
    sync(g_hRisEnable, g_hRisSharp, g_hRisVal, g_hRisHint, g_risState,
         g_risState.supported ? L""
                              : T(L"RIS недоступен в драйвере AMD"));
    TilesRefresh(); // v2.9.0: RSR/RIS tiles show the same readback
}
static void GfxRefreshUi(const char* why) {
    if (!g_hRsrEnable) return;
    GfxReadBoth(why);
    GfxSyncUi();
}
static void GfxSetEnabled(bool isRsr, bool on) {
    const char* name = isRsr ? "rsr" : "ris";
    ADLX_RESULT rSet = -1;
    if (AdlxInit() && g_adlxSys && g_adlxGpu) {
        IADLX3DSettingsServices* svc = nullptr;
        if (g_adlxSys->pVtbl->Get3DSettingsServices(g_adlxSys, &svc) == 0 && svc) {
            if (isRsr) {
                IADLX3DRadeonSuperResolution* f = nullptr;
                if (svc->pVtbl->GetRadeonSuperResolution(svc, &f) == 0 && f) {
                    rSet = f->pVtbl->SetEnabled(f, on ? 1 : 0);
                    f->pVtbl->Release(f);
                }
            } else {
                IADLX3DImageSharpening* f = nullptr;
                if (svc->pVtbl->GetImageSharpening(svc, g_adlxGpu, &f) == 0 && f) {
                    rSet = f->pVtbl->SetEnabled(f, on ? 1 : 0);
                    f->pVtbl->Release(f);
                }
            }
            svc->pVtbl->Release(svc);
        }
    }
    Log("gfx %s SetEnabled(%d) result=%d", name, on ? 1 : 0, (int)rSet);
    GfxReadBoth(isRsr ? "rsr toggle" : "ris toggle");
    GfxSyncUi();
    const GfxFeature& f = isRsr ? g_rsrState : g_risState;
    if (rSet != 0 || f.enabled != on)
        SetStatus(isRsr ? T(L"Откройте AMD Adrenalin и включите GPU Scaling")
                        : T(L"Драйвер отклонил RIS — см. лог"));
    else
        SetStatus(isRsr ? (on ? T(L"RSR включён") : T(L"RSR выключен"))
                        : (on ? T(L"RIS включён") : T(L"RIS выключен")));
}
// v2.9.0: sharpness is set enable-first. Proven by the user log
// 2026-12-31: with RIS disabled, SetSharpness(10) returns
// ADLX_FAIL (3) and sharpness stays 100, so the tile enabled
// at 100 and the next press turned it off — the 10..100 cycle
// never happened for RIS. With RIS enabled SetSharpness works
// (result=0). So whenever sharpness is set while the feature
// is off (tile cycle start, slider moved while off), enable
// first, then set sharpness, then read back. Same order for
// RSR: its cycle already worked and readback confirms it.
static void GfxSetSharpness(bool isRsr, int value) {
    const char* name = isRsr ? "rsr" : "ris";
    const bool wasEnabled = (isRsr ? g_rsrState : g_risState).enabled;
    int snapped = GfxSnapSharpness(isRsr ? g_rsrState : g_risState, value);
    ADLX_RESULT rSet = -1, rEnable = 0;
    if (AdlxInit() && g_adlxSys && g_adlxGpu) {
        IADLX3DSettingsServices* svc = nullptr;
        if (g_adlxSys->pVtbl->Get3DSettingsServices(g_adlxSys, &svc) == 0 && svc) {
            if (isRsr) {
                IADLX3DRadeonSuperResolution* f = nullptr;
                if (svc->pVtbl->GetRadeonSuperResolution(svc, &f) == 0 && f) {
                    if (!wasEnabled)
                        rEnable = f->pVtbl->SetEnabled(f, 1);
                    rSet = f->pVtbl->SetSharpness(f, snapped);
                    f->pVtbl->Release(f);
                }
            } else {
                IADLX3DImageSharpening* f = nullptr;
                if (svc->pVtbl->GetImageSharpening(svc, g_adlxGpu, &f) == 0 && f) {
                    if (!wasEnabled)
                        rEnable = f->pVtbl->SetEnabled(f, 1);
                    rSet = f->pVtbl->SetSharpness(f, snapped);
                    f->pVtbl->Release(f);
                }
            }
            svc->pVtbl->Release(svc);
        }
    }
    if (!wasEnabled)
        Log("gfx %s SetEnabled(1) result=%d (enable-first before sharpness)",
            name, (int)rEnable);
    Log("gfx %s SetSharpness(%d) result=%d", name, snapped, (int)rSet);
    GfxReadBoth(isRsr ? "rsr sharpness" : "ris sharpness");
    GfxSyncUi();
    const GfxFeature& f = isRsr ? g_rsrState : g_risState;
    if (rSet != 0 || rEnable != 0)
        SetStatus(isRsr ? T(L"Откройте AMD Adrenalin и включите GPU Scaling")
                        : T(L"Драйвер отклонил RIS — см. лог"));
    else {
        wchar_t b[64];
        // Slider/tile while off enables the feature: say so.
        if (!wasEnabled)
            swprintf(b, 64, isRsr ? T(L"RSR включён, резкость: %d")
                                  : T(L"RIS включён, резкость: %d"),
                     f.sharpness);
        else
            swprintf(b, 64, isRsr ? T(L"Резкость RSR: %d")
                                  : T(L"Резкость RIS: %d"), f.sharpness);
        SetStatus(b);
    }
}

// v2.9.0: RSR/RIS tile cycle, deterministic as the user asked:
// off -> press turns it on at sharpness 10 -> every press
// raises sharpness to the next ten (85 -> 90 -> 100) -> at
// 100 the next press turns it off. The driver's stored
// sharpness is NOT kept on tile enable: with stored 100 the
// old build enabled at 100 and the next press turned it off,
// so the 10..100 cycle never happened (user log 2026-12-31).
// Sliders in the section still set any value; the tile then
// continues the cycle from the actual readback value. Both
// states are re-read after every step (mutual exclusion in
// the driver shows as fact on tiles and section controls).
static void GfxTileCycle(bool isRsr) {
    const char* name = isRsr ? "rsr" : "ris";
    GfxReadBoth(isRsr ? "rsr tile" : "ris tile");
    const GfxFeature& f = isRsr ? g_rsrState : g_risState;
    const bool wasEnabled = f.enabled;
    const int wasSharp = f.sharpness;
    Log("tile %s press: supported=%d enabled=%d sharpness=%d",
        name, f.supported ? 1 : 0, f.enabled ? 1 : 0, f.sharpness);
    if (!f.supported) {
        GfxSyncUi();
        SetStatus(isRsr
            ? T(L"Откройте AMD Adrenalin и включите GPU Scaling")
            : T(L"RIS недоступен в драйвере AMD"));
        Log("tile %s: unavailable, nothing changed", name);
        return;
    }
    const char* action;
    if (!f.enabled) {
        // GfxSetSharpness enables first, then sets 10: the
        // driver rejects RIS sharpness while disabled.
        action = "enable at 10";
        GfxSetSharpness(isRsr, 10);
    } else if (f.sharpness >= 100) {
        action = "disable at 100";
        GfxSetEnabled(isRsr, false);
    } else {
        int next = (f.sharpness / 10 + 1) * 10;
        if (next > 100) next = 100;
        if (next < 10) next = 10;
        action = "raise sharpness";
        GfxSetSharpness(isRsr, next);
    }
    const GfxFeature& now = isRsr ? g_rsrState : g_risState;
    Log("tile %s cycle: was enabled=%d sharpness=%d -> %s -> "
        "now enabled=%d sharpness=%d (other enabled=%d)",
        name, wasEnabled ? 1 : 0, wasSharp, action,
        now.enabled ? 1 : 0, now.sharpness,
        (isRsr ? g_risState : g_rsrState).enabled ? 1 : 0);
    if (now.enabled) {
        wchar_t b[64];
        swprintf(b, 64, isRsr ? T(L"Резкость RSR: %d")
                              : T(L"Резкость RIS: %d"), now.sharpness);
        SetStatus(b);
    }
    TilesRefresh();
}

// PDH via dynamic load (pdh.dll), English counter names so the
// Windows UI language does not matter.
typedef LONG PDH_STATUS_L;
struct PdhApi {
    bool tried = false, ok = false;
    PDH_STATUS_L (WINAPI* OpenQuery)(LPCWSTR, DWORD_PTR, HANDLE*);
    PDH_STATUS_L (WINAPI* AddEnglishCounter)(HANDLE, LPCWSTR,
                                             DWORD_PTR, HANDLE*);
    PDH_STATUS_L (WINAPI* CollectQueryData)(HANDLE);
    PDH_STATUS_L (WINAPI* GetFormattedCounterValue)(HANDLE, DWORD,
                                                    LPDWORD, void*);
    PDH_STATUS_L (WINAPI* GetFormattedCounterArray)(HANDLE, DWORD,
                                                    LPDWORD, LPDWORD,
                                                    void*);
};
static PdhApi g_pdh;
static HANDLE g_pdhQuery = nullptr;
static HANDLE g_pdhCpuLoad = nullptr, g_pdhCpuFreq = nullptr;
static HANDLE g_pdhGpuEngine = nullptr, g_pdhGpuDed = nullptr,
              g_pdhGpuShr = nullptr;
static bool g_pdhWarm = false;
static bool PdhInit() {
    if (g_pdhQuery) return true;
    if (g_pdh.tried) return false;
    g_pdh.tried = true;
    HMODULE h = LoadLibraryW(L"pdh.dll");
    if (!h) { Log("pdh: LoadLibrary failed err=%lu", GetLastError()); return false; }
    g_pdh.OpenQuery = (decltype(g_pdh.OpenQuery))
        GetProcAddress(h, "PdhOpenQueryW");
    g_pdh.AddEnglishCounter = (decltype(g_pdh.AddEnglishCounter))
        GetProcAddress(h, "PdhAddEnglishCounterW");
    g_pdh.CollectQueryData = (decltype(g_pdh.CollectQueryData))
        GetProcAddress(h, "PdhCollectQueryData");
    g_pdh.GetFormattedCounterValue =
        (decltype(g_pdh.GetFormattedCounterValue))
        GetProcAddress(h, "PdhGetFormattedCounterValue");
    g_pdh.GetFormattedCounterArray =
        (decltype(g_pdh.GetFormattedCounterArray))
        GetProcAddress(h, "PdhGetFormattedCounterArrayW");
    if (!g_pdh.OpenQuery || !g_pdh.AddEnglishCounter ||
        !g_pdh.CollectQueryData || !g_pdh.GetFormattedCounterValue ||
        !g_pdh.GetFormattedCounterArray) {
        Log("pdh: missing exports");
        return false;
    }
    PDH_STATUS_L st = g_pdh.OpenQuery(nullptr, 0, &g_pdhQuery);
    if (st != 0 || !g_pdhQuery) {
        Log("pdh: PdhOpenQuery status=0x%08lX", (unsigned long)st);
        g_pdhQuery = nullptr;
        return false;
    }
    auto add = [&](const wchar_t* path, HANDLE& out) {
        PDH_STATUS_L s2 = g_pdh.AddEnglishCounter(g_pdhQuery, path, 0, &out);
        if (s2 != 0) {
            Log("pdh: AddEnglishCounter status=0x%08lX", (unsigned long)s2);
            out = nullptr;
        }
    };
    add(L"\\Processor(_Total)\\% Processor Time", g_pdhCpuLoad);
    add(L"\\Processor Information(_Total)\\Processor Frequency",
        g_pdhCpuFreq);
    add(L"\\GPU Engine(*)\\Utilization Percentage", g_pdhGpuEngine);
    add(L"\\GPU Adapter Memory(*)\\Dedicated Usage", g_pdhGpuDed);
    add(L"\\GPU Adapter Memory(*)\\Shared Usage", g_pdhGpuShr);
    g_pdh.CollectQueryData(g_pdhQuery); // warmup for % counters
    g_pdh.ok = true;
    Log("pdh: ready cpuLoad=%d cpuFreq=%d gpuEngine=%d gpuMem=%d",
        g_pdhCpuLoad ? 1 : 0, g_pdhCpuFreq ? 1 : 0,
        g_pdhGpuEngine ? 1 : 0, g_pdhGpuDed ? 1 : 0);
    return true;
}
struct PdhFmtValue { DWORD CStatus; double doubleValue; };
struct PdhFmtItem { LPWSTR szName; PdhFmtValue FmtValue; };
static bool PdhSingle(HANDLE counter, double& out) {
    if (!counter) return false;
    PdhFmtValue v = {};
    PDH_STATUS_L st = g_pdh.GetFormattedCounterValue(
        counter, 0x00000200 /*PDH_FMT_DOUBLE*/, nullptr, &v);
    if (st != 0 || v.CStatus != 0) return false;
    out = v.doubleValue;
    return true;
}
static bool PdhArraySumMax(HANDLE counter, double& sum, double& mx) {
    sum = 0; mx = 0;
    if (!counter) return false;
    DWORD bufSize = 0, count = 0;
    PDH_STATUS_L st = g_pdh.GetFormattedCounterArray(
        counter, 0x00000200, &bufSize, &count, nullptr);
    if (bufSize == 0) return false;
    std::vector<char> buf(bufSize);
    auto* items = (PdhFmtItem*)buf.data();
    st = g_pdh.GetFormattedCounterArray(counter, 0x00000200,
                                        &bufSize, &count, items);
    if (st != 0) return false;
    for (DWORD i = 0; i < count; i++) {
        double val = items[i].FmtValue.doubleValue;
        if (val < 0) continue;
        sum += val;
        if (val > mx) mx = val;
    }
    return true;
}

// --- metrics (same selection logic as LunaOverlay v3.10) ---
struct OvMetrics {
    double fps = -1, frametime = -1, ping = -1;
    DWORD framePid = 0; // v2.5.6: game owning fps/frametime
    double cpuLoad = -1, cpuClock = -1, cpuPower = -1, cpuTemp = -1,
           vrTemp = -1, pwrTemp = -1; // firmware power-zone temp
    double gpuLoad = -1, gpuClock = -1, gpuTemp = -1;
    double ramUsed = -1, ramTotal = -1, ramClock = -1;
    double vramUsed = -1, vramTotal = -1, vramClock = -1;
    double battery = -1, fan = -1;
    long battAc = 0, battCharging = 0, battEstMode = 0,
         battEstMin = -1; // v1.9.6 overlay battery time
    long limMode = -1, limSpl = -1, limSppt = -1, limFppt = -1;
};

static bool g_ovSensorsOk = false;
// v2.5.0 built-in fill: GPU from ADLX, CPU/RAM from Windows,
// temperatures/fan/limits from firmware cache. Unavailable
// values stay -1 (honest "--"), never fake zeros.
static void OvFillNative(OvMetrics& m) {
    bool adlx = AdlxInit();
    g_ovSensorsOk = adlx;
    if (adlx) {
        IADLXMetrics* met = nullptr;
        ADLX_RESULT r = g_adlxPerf->pVtbl->GetCurrentGPUMetrics(
            g_adlxPerf, g_adlxGpu, &met);
        if (r == 0 && met) {
            adlx_double d = 0; adlx_int i = 0;
            if (met->pVtbl->GPUUsage(met, &d) == 0 && d >= 0)
                m.gpuLoad = d > 100 ? 100 : d;
            if (met->pVtbl->GPUClockSpeed(met, &i) == 0 && i > 0)
                m.gpuClock = (double)i;
            if (met->pVtbl->GPUVRAMClockSpeed(met, &i) == 0 && i > 0)
                m.vramClock = (double)i;
            if (met->pVtbl->GPUTemperature(met, &d) == 0 && d > 0)
                m.gpuTemp = d;
            if (met->pVtbl->GPUPower(met, &d) == 0 && d >= 0)
                m.cpuPower = d; // APU package power on this device
            if (met->pVtbl->GPUVRAM(met, &i) == 0 && i >= 0)
                m.vramUsed = i / 1024.0;
            if (g_adlxVramTotalMb > 0)
                m.vramTotal = g_adlxVramTotalMb / 1024.0;
            met->pVtbl->Release(met);
        } else {
            static bool logged = false;
            if (!logged) {
                logged = true;
                Log("adlx: GetCurrentGPUMetrics result=%d", r);
            }
            g_ovSensorsOk = false;
        }
    }
    if (PdhInit()) {
        g_pdh.CollectQueryData(g_pdhQuery);
        double v;
        if (PdhSingle(g_pdhCpuLoad, v) && v >= 0)
            m.cpuLoad = v > 100 ? 100 : v;
        if (PdhSingle(g_pdhCpuFreq, v) && v > 100)
            m.cpuClock = v;
        if (m.gpuLoad < 0) { // PDH fallback if ADLX is dead
            double sum, mx;
            if (PdhArraySumMax(g_pdhGpuEngine, sum, mx) && mx > 0)
                m.gpuLoad = mx > 100 ? 100 : mx;
        }
        if (m.vramUsed < 0) {
            double sumD, mxD, sumS, mxS;
            bool okD = PdhArraySumMax(g_pdhGpuDed, sumD, mxD);
            bool okS = PdhArraySumMax(g_pdhGpuShr, sumS, mxS);
            if (okD || okS)
                m.vramUsed = ((okD ? mxD : 0) + (okS ? mxS : 0)) /
                             1073741824.0;
        }
    }
    MEMORYSTATUSEX ms = {};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms) && ms.ullTotalPhys > 0) {
        m.ramTotal = ms.ullTotalPhys / 1073741824.0;
        m.ramUsed = (ms.ullTotalPhys - ms.ullAvailPhys) / 1073741824.0;
    }
    if (m.pwrTemp < 0 && g_ovGpuTemp > 0) m.pwrTemp = (double)g_ovGpuTemp;
    if (m.cpuTemp < 0 && g_ovCpuTemp > 0) m.cpuTemp = (double)g_ovCpuTemp;
    if (m.gpuTemp < 0 && g_ovGpuTemp > 0) m.gpuTemp = (double)g_ovGpuTemp;
    if (m.vrTemp < 0) m.vrTemp = (double)g_ovVr;
}
static OvMetrics OvCollect(const OvCfg& c) {
    OvMetrics m;
    bool needFrames = c.blocks[OVB_FPS] || c.blocks[OVB_FT] ||
                      c.blocks[OVB_GRAPH];
    if (needFrames) {
        // v2.5.1 frame source: 0 own ETW, 1 RTSS, 2 auto.
        // Own/auto: foreground process frames; if the panel is
        // foreground, the most recent process with fresh frames.
        if (c.frameSource == 1) {
            g_ovFrameEff = 1;
            OvReadRTSS();
            if (g_ovFps > 0) {
                m.fps = g_ovFps; m.frametime = g_ovFrametime;
                m.framePid = g_ovFramePid;
            }
        } else if (!FrameCaptureEnsure() &&
                   (c.frameSource == 2 || RtssSharedMemoryOk())) {
            // v2.7.2: own source too falls back to RTSS frames
            // at runtime while the ETW session is down and RTSS
            // is actually running; the ini choice is unchanged
            // and ETW takes over again once it recovers.
            if (g_ovFrameEff != 1)
                Log("frames: ETW unavailable, falling back to RTSS (source=%d)",
                    c.frameSource);
            g_ovFrameEff = 1;
            OvReadRTSS();
            if (g_ovFps > 0) {
                m.fps = g_ovFps; m.frametime = g_ovFrametime;
                m.framePid = g_ovFramePid;
            }
        } else {
            g_ovFrameEff = 0;
            DWORD fgPid = 0;
            HWND fg = GetForegroundWindow();
            if (fg) GetWindowThreadProcessId(fg, &fgPid);
            bool panelFg = !fg || fg == g_hwnd || IsChild(g_hwnd, fg);
            double fps, ft;
            if (!panelFg && OvFramePidAllowed(fgPid)) {
                // Foreground game: its frames only. No frames
                // means an honest dash, never a background app.
                g_ovFramePid = fgPid; // current game, frames may resume
                if (EtwFramesForPid(fgPid, &fps, &ft)) {
                    m.fps = fps; m.frametime = ft;
                    m.framePid = fgPid;
                    g_ovFrameHiddenExe.clear();
                }
            } else if (!panelFg) {
                // Desktop/browser/messenger foreground: dash,
                // unless this is Alt-Tab away from the game we
                // were just showing and it still presents.
                if (g_ovFramePid && g_ovFramePid != fgPid &&
                    OvFramePidAllowed(g_ovFramePid) &&
                    EtwFramesForPid(g_ovFramePid, &fps, &ft)) {
                    m.fps = fps; m.frametime = ft;
                    m.framePid = g_ovFramePid;
                } else {
                    OvFrameHiddenLog(OvPidExeName(fgPid));
                    g_ovFramePid = 0;
                }
            } else {
                // Panel foreground: freshest non-excluded process
                // with frames (the game under the panel).
                std::vector<std::pair<int64_t, DWORD>> cand;
                AcquireSRWLockShared(&g_frameLock);
                for (auto& kv : g_frameProcs)
                    if (!kv.second.ts.empty())
                        cand.push_back({kv.second.ts.back(), kv.first});
                ReleaseSRWLockShared(&g_frameLock);
                std::sort(cand.begin(), cand.end(),
                          [](const auto& a, const auto& b) {
                              return a.first > b.first;
                          });
                for (auto& cd : cand) {
                    if (!OvFramePidAllowed(cd.second)) continue;
                    if (EtwFramesForPid(cd.second, &fps, &ft)) {
                        m.fps = fps; m.frametime = ft;
                        m.framePid = cd.second;
                        g_ovFramePid = cd.second;
                        g_ovFrameHiddenExe.clear();
                        break;
                    }
                }
            }
        }
    }
    m.fan = (double)g_ovFan;
    m.vrTemp = (double)g_ovVr;
    m.limMode = g_ovLimMode; m.limSpl = g_ovLimSpl;
    m.limSppt = g_ovLimSppt; m.limFppt = g_ovLimFppt;
    m.ping = (double)g_ovPingMs;
    m.battAc = g_ovBattAc; m.battCharging = g_ovBattCharging;
    m.battEstMode = g_ovBattEstMode; m.battEstMin = g_ovBattEstMin;
    if (g_ovBattPct >= 0) m.battery = (double)g_ovBattPct;
    bool needHw = c.blocks[OVB_PWRT] || c.blocks[OVB_PWR] ||
                  c.blocks[OVB_CPU] ||
                  c.blocks[OVB_GPU] || c.blocks[OVB_RAM] ||
                  c.blocks[OVB_VRAM] || c.blocks[OVB_VR] ||
                  c.blocks[OVB_FAN] || c.blocks[OVB_BAT];
    if (!needHw) return m;
    // v2.5.8: built-in sensors only (ADLX + Windows +
    // firmware cache); the HWiNFO source was removed with
    // its UI block. Unavailable values stay honest "--".
    OvFillNative(m);
    return m;
}

struct OvSegment { std::wstring text; COLORREF color; };
static std::vector<OvSegment> OvBuildSegments(const OvCfg& c,
                                              const OvMetrics& m) {
    std::vector<OvSegment> s;
    auto num = [&](double v, const char* fmt) {
        if (v < 0) return std::string("--");
        char buf[64]; snprintf(buf, sizeof(buf), fmt, v);
        return std::string(buf);
    };
    auto add = [&](const char* label, const std::string& value,
                   COLORREF col) {
        std::string t = c.labels ? std::string(label) + " " + value : value;
        s.push_back({OvWiden(t), col});
    };
    // Alert highlighting (v1.2): level 1 = yellow, 2 = red,
    // overrides the palette color for that block, live per update.
    auto alert = [&](COLORREF base, int lvl) -> COLORREF {
        if (!c.alerts || lvl <= 0) return base;
        return lvl >= 2 ? RGB(255, 60, 60) : RGB(255, 180, 0);
    };
    auto tempLvl = [&](double t) {
        return t >= 85 ? 2 : t >= 75 ? 1 : 0;
    };
    if (c.blocks[OVB_FPS]) add("FPS", num(m.fps, "%.0f"), c.colFps);
    if (c.blocks[OVB_PWRT])
        add("PWR", num(m.pwrTemp, "%.0f") + "\xC2\xB0""C",
            alert(c.colPwr, tempLvl(m.pwrTemp)));
    if (c.blocks[OVB_PWR]) {
        int lvl = 0; // near/over the SPL limit
        if (m.cpuPower >= 0 && m.limSpl > 0)
            lvl = m.cpuPower >= m.limSpl ? 2
                : m.cpuPower >= 0.9 * m.limSpl ? 1 : 0;
        add("PWR", num(m.cpuPower, "%.0f") + "W", alert(c.colPwr, lvl));
    }
    if (c.blocks[OVB_LIM]) {
        std::string lim = "--";
        if (m.limSpl > 0 && m.limSppt > 0 && m.limFppt > 0) {
            const char* prefix = m.limMode == 1 ? "QUI " :
                                 m.limMode == 2 ? "BAL " :
                                 m.limMode == 3 ? "PER " : "";
            char buf[64];
            snprintf(buf, sizeof(buf), "%s%ld/%ld/%ldW", prefix,
                     m.limSpl, m.limSppt, m.limFppt);
            lim = buf;
        }
        add("LIM", lim, c.colLim);
    }
    if (c.blocks[OVB_CPU]) {
        std::string t = num(m.cpuLoad, "%.0f") + "% " +
            (m.cpuClock >= 0 ? num(m.cpuClock / 1000.0, "%.2f") + "GHz"
                             : std::string("--"));
        if (m.cpuTemp >= 0) t += " " + num(m.cpuTemp, "%.0f") + "\xC2\xB0""C";
        add("CPU", t, alert(c.colCpu, tempLvl(m.cpuTemp)));
    }
    if (c.blocks[OVB_GPU]) {
        std::string t = num(m.gpuLoad, "%.0f") + "% " +
                        num(m.gpuClock, "%.0f") + "MHz";
        if (m.gpuTemp >= 0) t += " " + num(m.gpuTemp, "%.0f") + "\xC2\xB0""C";
        add("GPU", t, alert(c.colGpu, tempLvl(m.gpuTemp)));
    }
    if (c.blocks[OVB_RAM]) {
        std::string t = num(m.ramUsed, "%.1f");
        if (m.ramTotal > 0) t += "/" + num(m.ramTotal, "%.0f");
        t += "GB";
        if (m.ramClock > 0) t += " " + num(m.ramClock * 2, "%.0f") + "MT/s";
        int lvl = 0;
        if (m.ramUsed >= 0 && m.ramTotal > 0) {
            double pct = m.ramUsed * 100.0 / m.ramTotal;
            lvl = pct >= 90 ? 2 : pct >= 80 ? 1 : 0;
        }
        add("RAM", t, alert(c.colRam, lvl));
    }
    if (c.blocks[OVB_VRAM]) {
        std::string t = num(m.vramUsed, "%.1f") + "GB";
        if (m.vramClock > 0) t += " " + num(m.vramClock, "%.0f") + "MHz";
        int lvl = 0; // only when total VRAM is known
        if (m.vramUsed >= 0 && m.vramTotal > 0) {
            double pct = m.vramUsed * 100.0 / m.vramTotal;
            lvl = pct >= 90 ? 2 : pct >= 80 ? 1 : 0;
        }
        add("VRAM", t, alert(c.colVram, lvl));
    }
    if (c.blocks[OVB_VR] && m.vrTemp >= 0)
        add("VR", num(m.vrTemp, "%.0f") + "\xC2\xB0""C",
            alert(c.colCpu, tempLvl(m.vrTemp)));
    if (c.blocks[OVB_FAN])
        add("FAN", num(m.fan, "%.0f") + "rpm",
            alert(c.colFan, m.fan >= 6000 ? 2 : m.fan >= 5500 ? 1 : 0));
    if (c.blocks[OVB_BAT]) {
        // v1.9.6: compact time suffix, e.g. "72% ~2:15" on
        // battery, "72% +0:40" to full while charging,
        // "72% AC" on mains. Plain percent while the
        // estimate is not stable yet or the checkbox is off.
        std::string t = num(m.battery, "%.0f") + "%";
        if (c.batTime && m.battery >= 0) {
            char tb[32];
            if (m.battEstMode < 0 && m.battEstMin >= 0) {
                snprintf(tb, sizeof(tb), " ~%ld:%02ld",
                         m.battEstMin / 60, m.battEstMin % 60);
                t += tb;
            } else if (m.battCharging && m.battEstMode > 0 &&
                       m.battEstMin >= 0) {
                snprintf(tb, sizeof(tb), " +%ld:%02ld",
                         m.battEstMin / 60, m.battEstMin % 60);
                t += tb;
            } else if (m.battAc) t += " AC";
        }
        add("BAT", t,
            alert(c.colBat, m.battery < 0 ? 0
                  : m.battery <= 20 ? 2 : m.battery <= 35 ? 1 : 0));
    }
    if (c.blocks[OVB_PING])
        add("PING", num(m.ping, "%.0f") + "ms",
            alert(c.colBat, m.ping >= 100 ? 2 : m.ping >= 60 ? 1 : 0));
    if (c.blocks[OVB_FT]) add("FT", num(m.frametime, "%.1f") + "ms", c.colFps);
    bool needHw = c.blocks[OVB_PWRT] || c.blocks[OVB_PWR] ||
                  c.blocks[OVB_CPU] ||
                  c.blocks[OVB_GPU] || c.blocks[OVB_RAM] ||
                  c.blocks[OVB_VRAM] || c.blocks[OVB_BAT];

    if (needHw && !g_ovSensorsOk)
        s.push_back({T(L"[Датчики: нет данных — ADLX недоступен]"),
                     RGB(255, 90, 90)});
    bool needFrames = c.blocks[OVB_FPS] || c.blocks[OVB_FT] ||
                      c.blocks[OVB_GRAPH];
    if (needFrames && g_ovFrameEff == 1 && !g_ovRtssOk)
        s.push_back({T(L"[RTSS не запущен]"), RGB(255, 90, 90)});
    if (needFrames && g_ovFrameEff == 0 && !g_frameEtwOk)
        s.push_back({T(L"[Кадры: нет данных — ETW недоступен]"),
                     RGB(255, 90, 90)});
    return s;
}

// Overlay-thread-only render state.
static std::vector<OvSegment> g_ovSegments;
// v2.5.3: frame-time graph is a continuous ring, RTSS-style.
// Samples scroll left, newest always at the right edge; the
// line never restarts from the left. A transient tick with no
// frame time (ETW batch gap, RTSS window rollover) must not
// wipe the history: only a sustained absence (out of game)
// clears it, so the graph has no breaks in game.
static const int OV_FT_HISTORY = 160;
static std::deque<double> g_ovFtHistory;
// v2.5.6: switching the active window (snipping tool,
// Alt-Tab) must not reset the graph. The history survives
// up to 30 s without frames and is cleared only on a game
// change or after that long absence; on return to the game
// the line continues from the old history (the gap draws
// as one straight segment). The graph still hides after
// ~2 s out of game, as in v2.5.2 - hidden, not wiped.
static DWORD g_ovFtPid = 0;        // game owning the history
static ULONGLONG g_ovFtLastMs = 0; // last tick with frames
static const ULONGLONG OV_FT_KEEP_MS = 30000;
static const ULONGLONG OV_FT_SHOW_MS = 2000;
static int OvDeckHeight(const OvCfg& c); // v2.6.5, below
static int OvTopHeight(const OvCfg& c) {
    if (c.style == 1) return OvDeckHeight(c); // Steam Deck bar
    return c.fontSize + (c.blocks[OVB_GRAPH] ? 52 : 12);
}
static int OvColumnHeight(const OvCfg& c) {
    int lines = (int)g_ovSegments.size();
    if (lines < 1) {
        lines = 0;
        for (int i = 0; i < OVB_GRAPH; i++) if (c.blocks[i]) lines++;
        if (lines < 1) lines = 1;
    }
    return 2 + lines * (c.fontSize + 4) + (c.blocks[OVB_GRAPH] ? 48 : 8);
}

// v2.6.5: Steam Deck style. A compact dark translucent bar
// across the top, label-over-value columns like the Deck
// Performance Overlay: FPS large, then frame time, CPU/GPU
// load+temp, RAM, battery with time, power; the remaining
// blocks (VRAM/LIM/FAN/VR/PING) follow when their checkboxes
// are on. Same built-in sensors and frame capture, same
// block checkboxes, alerts recolor the accent. The frame-
// time graph is a thin line in a strip under the row.
static OvMetrics g_ovLastMetrics; // overlay thread only
static int OvDeckHeight(const OvCfg& c) {
    return c.fontSize + 36 + (c.blocks[OVB_GRAPH] ? 20 : 0);
}
static void OvPaintDeck(HDC dc, int W, int H, const OvCfg& c,
                        unsigned char* bits) {
    const OvMetrics& m = g_ovLastMetrics;
    // Dark translucent background (per-pixel alpha; the
    // alpha pass in OvPaint keeps preset alpha bytes).
    RECT bg{0, 0, W, H};
    HBRUSH br = CreateSolidBrush(RGB(12, 16, 22));
    FillRect(dc, &bg, br);
    DeleteObject(br);
    for (int i = 0; i < W * H; i++) bits[i * 4 + 3] = 215;
    struct Group {
        std::wstring label, value;
        COLORREF accent;
        bool big = false;
        int width = 0;
    };
    std::vector<Group> gs;
    auto num = [&](double v, const char* fmt) {
        if (v < 0) return std::string("--");
        char buf[64]; snprintf(buf, sizeof(buf), fmt, v);
        return std::string(buf);
    };
    auto alert = [&](COLORREF base, int lvl) -> COLORREF {
        if (!c.alerts || lvl <= 0) return base;
        return lvl >= 2 ? RGB(255, 70, 70) : RGB(255, 190, 60);
    };
    auto tempLvl = [&](double t) {
        return t >= 85 ? 2 : t >= 75 ? 1 : 0;
    };
    auto add = [&](const wchar_t* label, const std::string& value,
                   COLORREF accent, bool big = false) {
        gs.push_back({c.labels ? std::wstring(label) : std::wstring(),
                      OvWiden(value), accent, big, 0});
    };
    const COLORREF kFps = RGB(90, 230, 120), kCpu = RGB(80, 190, 255),
                   kGpu = RGB(255, 130, 80), kRam = RGB(190, 150, 255),
                   kBat = RGB(120, 230, 190), kWhite = RGB(240, 245, 250);
    if (c.blocks[OVB_FPS])
        add(L"FPS", num(m.fps, "%.0f"), kFps, true);
    if (c.blocks[OVB_FT])
        add(L"FT", num(m.frametime, "%.1f") + " ms", kFps);
    if (c.blocks[OVB_CPU]) {
        std::string t = num(m.cpuLoad, "%.0f") + "%";
        if (m.cpuTemp >= 0)
            t += " " + num(m.cpuTemp, "%.0f") + "\xC2\xB0""C";
        add(L"CPU", t, alert(kCpu, tempLvl(m.cpuTemp)));
    }
    if (c.blocks[OVB_GPU]) {
        std::string t = num(m.gpuLoad, "%.0f") + "%";
        if (m.gpuTemp >= 0)
            t += " " + num(m.gpuTemp, "%.0f") + "\xC2\xB0""C";
        add(L"GPU", t, alert(kGpu, tempLvl(m.gpuTemp)));
    }
    if (c.blocks[OVB_RAM]) {
        std::string t = num(m.ramUsed, "%.1f");
        if (m.ramTotal > 0) t += "/" + num(m.ramTotal, "%.0f");
        t += " GB";
        int lvl = 0;
        if (m.ramUsed >= 0 && m.ramTotal > 0) {
            double pct = m.ramUsed * 100.0 / m.ramTotal;
            lvl = pct >= 90 ? 2 : pct >= 80 ? 1 : 0;
        }
        add(L"RAM", t, alert(kRam, lvl));
    }
    if (c.blocks[OVB_BAT]) {
        std::string t = num(m.battery, "%.0f") + "%";
        if (c.batTime && m.battery >= 0) {
            char tb[32];
            if (m.battEstMode < 0 && m.battEstMin >= 0) {
                snprintf(tb, sizeof(tb), " ~%ld:%02ld",
                         m.battEstMin / 60, m.battEstMin % 60);
                t += tb;
            } else if (m.battCharging && m.battEstMode > 0 &&
                       m.battEstMin >= 0) {
                snprintf(tb, sizeof(tb), " +%ld:%02ld",
                         m.battEstMin / 60, m.battEstMin % 60);
                t += tb;
            } else if (m.battAc) t += " AC";
        }
        add(L"BAT", t, alert(kBat, m.battery < 0 ? 0
                             : m.battery <= 20 ? 2
                             : m.battery <= 35 ? 1 : 0));
    }
    if (c.blocks[OVB_PWRT])
        add(L"PWR", num(m.pwrTemp, "%.0f") + "\xC2\xB0""C",
            alert(kWhite, tempLvl(m.pwrTemp)));
    if (c.blocks[OVB_PWR]) {
        int lvl = 0;
        if (m.cpuPower >= 0 && m.limSpl > 0)
            lvl = m.cpuPower >= m.limSpl ? 2
                : m.cpuPower >= 0.9 * m.limSpl ? 1 : 0;
        add(L"PWR", num(m.cpuPower, "%.0f") + " W",
            alert(kWhite, lvl));
    }
    if (c.blocks[OVB_VRAM])
        add(L"VRAM", num(m.vramUsed, "%.1f") + " GB", kRam);
    if (c.blocks[OVB_LIM]) {
        std::string lim = "--";
        if (m.limSpl > 0 && m.limSppt > 0 && m.limFppt > 0) {
            char buf[64];
            snprintf(buf, sizeof(buf), "%ld/%ld/%ld W",
                     m.limSpl, m.limSppt, m.limFppt);
            lim = buf;
        }
        add(L"LIM", lim, kWhite);
    }
    if (c.blocks[OVB_FAN])
        add(L"FAN", num(m.fan, "%.0f") + " rpm",
            alert(kWhite, m.fan >= 6000 ? 2 : m.fan >= 5500 ? 1 : 0));
    if (c.blocks[OVB_VR] && m.vrTemp >= 0)
        add(L"VR", num(m.vrTemp, "%.0f") + "\xC2\xB0""C",
            alert(kCpu, tempLvl(m.vrTemp)));
    if (c.blocks[OVB_PING])
        add(L"PING", num(m.ping, "%.0f") + " ms",
            alert(kWhite, m.ping >= 100 ? 2 : m.ping >= 60 ? 1 : 0));
    // Honest warnings (sensors/frames unavailable) ride at
    // the end in red, same text as the classic style.
    for (auto& seg : g_ovSegments)
        if (!seg.text.empty() && seg.text[0] == L'[')
            gs.push_back({L"", seg.text, RGB(255, 90, 90), false, 0});
    if (gs.empty()) return;
    int labelPx = std::max(10, c.fontSize - 4);
    int valuePx = c.fontSize + 2;
    int bigPx = c.fontSize + 11;
    auto mkFont = [&](int px, bool bold) {
        return CreateFontW(-px, 0, 0, 0, bold ? FW_BOLD : FW_NORMAL,
                           0, 0, 0, DEFAULT_CHARSET,
                           OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                           ANTIALIASED_QUALITY, DEFAULT_PITCH,
                           L"Segoe UI");
    };
    const int gap = 26, pad = 14;
    // Measure; if every enabled block does not fit the
    // screen width, shrink the fonts once instead of
    // running off the right edge.
    for (int pass = 0; pass < 2; pass++) {
        HFONT fLabel = mkFont(labelPx, false);
        HFONT fValue = mkFont(valuePx, true);
        HFONT fBig = mkFont(bigPx, true);
        int total = pad * 2;
        for (auto& g : gs) {
            SIZE sl{}, sv{};
            SelectObject(dc, fLabel);
            if (!g.label.empty())
                GetTextExtentPoint32W(dc, g.label.c_str(),
                                      (int)g.label.size(), &sl);
            SelectObject(dc, g.big ? fBig : fValue);
            GetTextExtentPoint32W(dc, g.value.c_str(),
                                  (int)g.value.size(), &sv);
            g.width = std::max((int)sl.cx, (int)sv.cx);
            total += g.width + gap;
        }
        total -= gap;
        if (pass == 0 && total > W && W > 200) {
            double k = (double)(W - pad * 2) / (total - pad * 2);
            labelPx = std::max(9, (int)(labelPx * k));
            valuePx = std::max(10, (int)(valuePx * k));
            bigPx = std::max(14, (int)(bigPx * k));
            DeleteObject(fLabel); DeleteObject(fValue);
            DeleteObject(fBig);
            continue;
        }
        SetBkMode(dc, TRANSPARENT);
        int x = pad;
        int graphH = c.blocks[OVB_GRAPH] ? 20 : 0;
        int rowH = H - graphH;
        for (size_t i = 0; i < gs.size(); i++) {
            Group& g = gs[i];
            if (i > 0) { // separator between columns
                HPEN pen = CreatePen(PS_SOLID, 1, RGB(52, 62, 74));
                HPEN oldPen = (HPEN)SelectObject(dc, pen);
                MoveToEx(dc, x - gap / 2, 7, nullptr);
                LineTo(dc, x - gap / 2, rowH - 7);
                SelectObject(dc, oldPen); DeleteObject(pen);
            }
            // Accent tick under the label, Deck-like.
            RECT tick{x, 4, x + std::min(g.width, 22), 6};
            HBRUSH tb = CreateSolidBrush(g.accent);
            FillRect(dc, &tick, tb);
            DeleteObject(tb);
            if (!g.label.empty()) {
                SelectObject(dc, fLabel);
                SetTextColor(dc, RGB(165, 178, 192));
                TextOutW(dc, x, 8, g.label.c_str(),
                         (int)g.label.size());
            }
            SelectObject(dc, g.big ? fBig : fValue);
            SetTextColor(dc, g.big ? g.accent : kWhite);
            int vy = g.big ? rowH - bigPx - 6
                           : rowH - valuePx - 8;
            TextOutW(dc, x, vy, g.value.c_str(),
                     (int)g.value.size());
            x += g.width + gap;
        }
        DeleteObject(fLabel); DeleteObject(fValue);
        DeleteObject(fBig);
        break;
    }
    // Thin frame-time line in the strip under the row.
    if (c.blocks[OVB_GRAPH] && g_ovFtHistory.size() > 1 &&
        GetTickCount64() - g_ovFtLastMs <= OV_FT_SHOW_MS) {
        int gw = W - pad * 2, gh = 14;
        int gx = pad, gy = H - 18;
        double mx = 33.3;
        for (double v : g_ovFtHistory) mx = std::max(mx, v);
        HPEN pen = CreatePen(PS_SOLID, 1, kFps);
        HPEN oldPen = (HPEN)SelectObject(dc, pen);
        for (size_t i = 0; i < g_ovFtHistory.size(); i++) {
            int px = gx + (int)((double)i /
                     (g_ovFtHistory.size() - 1) * gw);
            int py = gy + gh - (int)(g_ovFtHistory[i] / mx * gh);
            if (i == 0) MoveToEx(dc, px, py, nullptr);
            else LineTo(dc, px, py);
        }
        SelectObject(dc, oldPen); DeleteObject(pen);
    }
}

static void OvPaint(HWND hwnd) {
    OvCfg c = OvCfgCopy();
    RECT rc; GetClientRect(hwnd, &rc);
    PAINTSTRUCT ps; BeginPaint(hwnd, &ps); EndPaint(hwnd, &ps);
    int W = rc.right - rc.left, H = rc.bottom - rc.top;
    if (W <= 0 || H <= 0) return;
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = W; bmi.bmiHeader.biHeight = -H;
    bmi.bmiHeader.biPlanes = 1; bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC screen = GetDC(nullptr);
    HDC dc = CreateCompatibleDC(screen);
    HBITMAP bmp = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS,
                                   &bits, nullptr, 0);
    if (!bmp) { DeleteDC(dc); ReleaseDC(nullptr, screen); return; }
    HBITMAP oldBmp = (HBITMAP)SelectObject(dc, bmp);
    memset(bits, 0, (size_t)W * H * 4);
    if (c.style == 1) { // v2.6.5 Steam Deck bar
        OvPaintDeck(dc, W, H, c, (unsigned char*)bits);
    } else {
    HFONT font = CreateFontW(-c.fontSize, 0, 0, 0, FW_NORMAL, 0, 0, 0,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                             CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                             DEFAULT_PITCH, L"Segoe UI");
    HFONT old = (HFONT)SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    const int gap = c.fontSize;
    std::vector<int> widths; int total = 0, maxW = 0;
    for (auto& seg : g_ovSegments) {
        SIZE sz;
        GetTextExtentPoint32W(dc, seg.text.c_str(),
                              (int)seg.text.size(), &sz);
        widths.push_back(sz.cx); total += sz.cx + gap;
        maxW = std::max(maxW, (int)sz.cx);
    }
    if (total > 0) total -= gap;
    int graphY = c.fontSize + 8;
    bool graphShown = c.blocks[OVB_GRAPH] &&
        g_ovFtHistory.size() > 1 &&
        GetTickCount64() - g_ovFtLastMs <= OV_FT_SHOW_MS;
    // v2.9.0: text outline = the same string in near-black at
    // 8 one-pixel offsets under the colored pass. Near-black
    // (not pure 0) so the alpha pass below, which keys on
    // non-zero RGB, marks outline pixels opaque.
    auto drawSeg = [&](int x, int y, const OvSegment& seg) {
        if (c.textOutline) {
            SetTextColor(dc, RGB(2, 2, 2));
            for (int dy = -1; dy <= 1; dy++)
                for (int dx = -1; dx <= 1; dx++) {
                    if (!dx && !dy) continue;
                    TextOutW(dc, x + dx, y + dy, seg.text.c_str(),
                             (int)seg.text.size());
                }
        }
        SetTextColor(dc, seg.color);
        TextOutW(dc, x, y, seg.text.c_str(), (int)seg.text.size());
    };
    // v2.9.0: background plate bounds (classic style only; the
    // Steam Deck bar keeps its own background). The plate is
    // composited into the bits after the text pass, under
    // pixels the text/graph did not touch.
    RECT plate{0, 0, 0, 0};
    if (c.layout == 1) {
        int y = 2;
        for (auto& seg : g_ovSegments) {
            drawSeg(8, y, seg);
            y += c.fontSize + 4;
        }
        graphY = y + 4;
        plate = {0, 0, std::min(W, maxW + 16),
                 std::min(H, graphShown ? graphY + 38 : y + 4)};
    } else {
        int x = std::max(8, (W - total) / 2);
        int startX = x;
        for (size_t i = 0; i < g_ovSegments.size(); i++) {
            drawSeg(x, 2, g_ovSegments[i]);
            x += widths[i] + gap;
        }
        int gw0 = std::min(W - 16, 640);
        int gx0 = (W - gw0) / 2;
        plate.left = graphShown ? std::min(startX - 8, gx0 - 8)
                                : startX - 8;
        plate.right = graphShown
            ? std::max(startX + total + 8, gx0 + gw0 + 8)
            : startX + total + 8;
        plate.top = 0;
        plate.bottom = std::min(H, graphShown ? graphY + 38
                                              : c.fontSize + 8);
        if (plate.left < 0) plate.left = 0;
        if (plate.right > W) plate.right = W;
    }
    if (graphShown) {
        int gw = std::min(W - 16, 640), gh = 34;
        int gx = c.layout == 1 ? 8 : (W - gw) / 2, gy = graphY;
        double mx = 33.3;
        for (double v : g_ovFtHistory) mx = std::max(mx, v);
        // v2.5.4: no faint guide line under the graph.
        // v2.9.0: with the outline on, a 3px near-black line
        // under the 1px colored line keeps the graph readable
        // on light backgrounds without the plate.
        for (int pass = 0; pass < 2; pass++) {
            if (pass == 0 && !c.textOutline) continue;
            HPEN pen = CreatePen(PS_SOLID, pass == 0 ? 3 : 1,
                                 pass == 0 ? RGB(2, 2, 2) : c.colFps);
            HPEN oldPen = (HPEN)SelectObject(dc, pen);
            for (size_t i = 0; i < g_ovFtHistory.size(); i++) {
                // v2.5.5: the line always fills the graph width,
                // oldest sample at the left edge, newest at the
                // right edge, RTSS-style. Scaling by the current
                // sample count (not the 160-sample capacity) keeps
                // a young history from drawing as a short stub.
                int px = gx + (int)((double)i /
                         (g_ovFtHistory.size() - 1) * gw);
                int py = gy + gh - (int)(g_ovFtHistory[i] / mx * gh);
                if (i == 0) MoveToEx(dc, px, py, nullptr);
                else LineTo(dc, px, py);
            }
            SelectObject(dc, oldPen); DeleteObject(pen);
        }
    }
    SelectObject(dc, old); DeleteObject(font);
    // v2.9.0: plate composite. Text/graph pixels get alpha 255
    // in the shared pass below; here only untouched pixels
    // inside the plate rect receive the premultiplied dark
    // color at the chosen transparency, so the text itself stays
    // fully opaque over the translucent plate.
    if (c.bgPlate && !g_ovSegments.empty() &&
        plate.right > plate.left && plate.bottom > plate.top) {
        unsigned char* b = (unsigned char*)bits;
        int a = (100 - c.bgTransparency) * 255 / 100;
        if (a < 1) a = 1; if (a > 255) a = 255;
        unsigned char pr = (unsigned char)(12 * a / 255);
        unsigned char pg = (unsigned char)(16 * a / 255);
        unsigned char pb = (unsigned char)(22 * a / 255);
        for (int yy = plate.top; yy < plate.bottom; yy++) {
            unsigned char* row = b + (size_t)yy * W * 4;
            for (int xx = plate.left; xx < plate.right; xx++) {
                unsigned char* q = row + (size_t)xx * 4;
                if (!q[0] && !q[1] && !q[2] && !q[3]) {
                    q[0] = pb; q[1] = pg; q[2] = pr;
                    q[3] = (unsigned char)a;
                }
            }
        }
    }
    }
    unsigned char* px = (unsigned char*)bits;
    for (int i = 0; i < W * H; i++)
        if (!px[i * 4 + 3] &&
            (px[i * 4] || px[i * 4 + 1] || px[i * 4 + 2]))
            px[i * 4 + 3] = 255;
    RECT wr; GetWindowRect(hwnd, &wr);
    POINT dst{wr.left, wr.top}, src{0, 0};
    SIZE size{W, H};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, (BYTE)c.opacity, AC_SRC_ALPHA};
    UpdateLayeredWindow(hwnd, screen, &dst, &size, dc, &src, 0,
                        &blend, ULW_ALPHA);
    SelectObject(dc, oldBmp); DeleteObject(bmp); DeleteDC(dc);
    ReleaseDC(nullptr, screen);
}
// v2.6.0: overlay geometry from the monitor rect (physical px,
// per-monitor DPI aware), recomputed on every apply so a
// resolution/scale change can never leave it half off-screen.
static RECT OvMonitorRect(HWND hwnd) {
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{}; mi.cbSize = sizeof(mi);
    if (mon && GetMonitorInfoW(mon, &mi)) return mi.rcMonitor;
    RECT r{0, 0, GetSystemMetrics(SM_CXSCREEN),
           GetSystemMetrics(SM_CYSCREEN)};
    return r;
}
static void OvApplyWindow(HWND hwnd) {
    OvCfg c = OvCfgCopy();
    if (!c.enabled || c.layout == 2) {
        ShowWindow(hwnd, SW_HIDE);
        return;
    }
    RECT mon = OvMonitorRect(hwnd);
    // v2.6.5: the Steam Deck style is a top bar; the stored
    // layout (incl. left) is preserved for the classic style.
    if (OvEffectiveLayout(c) == 1)
        SetWindowPos(hwnd, HWND_TOPMOST, mon.left,
                     mon.top + c.topOffset,
                     280 * c.fontSize / 14 + 40,
                     OvColumnHeight(c), SWP_NOACTIVATE);
    else
        SetWindowPos(hwnd, HWND_TOPMOST, mon.left,
                     mon.top + c.topOffset, mon.right - mon.left,
                     OvTopHeight(c), SWP_NOACTIVATE);
    ShowWindow(hwnd, SW_SHOWNA);
    InvalidateRect(hwnd, nullptr, TRUE);
    RECT rc; GetWindowRect(hwnd, &rc);
    Log("overlay dock: monitor=%ld,%ld-%ld,%ld overlay=%ld,%ld-%ld,%ld layout=%d effLayout=%d classicLayout=%d style=%d",
        mon.left, mon.top, mon.right, mon.bottom,
        rc.left, rc.top, rc.right, rc.bottom, c.layout,
        OvEffectiveLayout(c), c.classicLayout, c.style);
}
static void OvTick(HWND hwnd) {
    OvCfg c = OvCfgCopy();
    if (!c.enabled || c.layout == 2) return;
    AcquireSRWLockExclusive(&g_ovCollectLock);
    OvMetrics m = OvCollect(c);
    ReleaseSRWLockExclusive(&g_ovCollectLock);
    ULONGLONG nowMs = GetTickCount64();
    if (m.frametime >= 0) {
        // Clear only on a game change or after a long
        // absence (>=30 s); an ordinary Alt-Tab or snip
        // keeps the history and the line continues.
        if ((g_ovFtPid && m.framePid && m.framePid != g_ovFtPid) ||
            (!g_ovFtHistory.empty() &&
             nowMs - g_ovFtLastMs > OV_FT_KEEP_MS))
            g_ovFtHistory.clear();
        if (m.framePid) g_ovFtPid = m.framePid;
        g_ovFtLastMs = nowMs;
        g_ovFtHistory.push_back(m.frametime);
        while ((int)g_ovFtHistory.size() > OV_FT_HISTORY)
            g_ovFtHistory.pop_front();
    } else if (!g_ovFtHistory.empty() &&
               nowMs - g_ovFtLastMs > OV_FT_KEEP_MS) {
        // 30 s without frames: really out of game, drop the
        // history. Shorter absences only hide the graph
        // (OV_FT_SHOW_MS in OvPaint), never wipe it.
        g_ovFtHistory.clear();
        g_ovFtPid = 0;
    }
    g_ovLastMetrics = m; // v2.6.5 deck style
    g_ovSegments = OvBuildSegments(c, m);
    {
        // v2.6.0: self-heal geometry every tick; after a
        // resolution/scale change the rect mismatches the
        // monitor and the overlay re-docks within 500 ms.
        RECT wr; GetWindowRect(hwnd, &wr);
        RECT mon = OvMonitorRect(hwnd);
        bool column = OvEffectiveLayout(c) == 1;
        int wantW = column ? 280 * c.fontSize / 14 + 40
                           : (int)(mon.right - mon.left);
        int wantH = column ? OvColumnHeight(c) : OvTopHeight(c);
        if (wr.left != mon.left || wr.top != mon.top + c.topOffset ||
            wr.right - wr.left != wantW ||
            wr.bottom - wr.top != wantH)
            OvApplyWindow(hwnd);
    }
    // Exclusive fullscreen / display-mode changes can leave a
    // topmost overlay behind the game even though its geometry
    // is unchanged. Reassert the topmost band every tick;
    // NOACTIVATE keeps focus with the game/panel.
    SetLastError(0);
    BOOL topOk = SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                              SWP_NOMOVE | SWP_NOSIZE |
                              SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (!topOk)
        Log("overlay topmost reassert failed err=%lu",
            GetLastError());
    InvalidateRect(hwnd, nullptr, TRUE);
}
static void OvReassertTopmost(const char* why) {
    if (!g_ovHwnd || !IsWindow(g_ovHwnd)) return;
    BOOL posted = PostMessageW(g_ovHwnd, WM_OV_APPLY, 0, 0);
    Log("overlay topmost reassert requested (%s): posted=%d err=%lu",
        why, posted ? 1 : 0, posted ? 0 : GetLastError());
}
static LRESULT CALLBACK OvWndProc(HWND hwnd, UINT msg, WPARAM wp,
                                  LPARAM lp) {
    switch (msg) {
        case WM_PAINT: OvPaint(hwnd); return 0;
        case WM_TIMER: OvTick(hwnd); return 0;
        case WM_OV_APPLY:
            OvTick(hwnd);
            OvApplyWindow(hwnd);
            return 0;
        case WM_DISPLAYCHANGE:
        case WM_DPICHANGED:
            OvApplyWindow(hwnd);
            return 0;
        case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
static DWORD WINAPI OvThreadProc(LPVOID param) {
    HINSTANCE inst = (HINSTANCE)param;
    WNDCLASSW wc{};
    wc.lpfnWndProc = OvWndProc;
    wc.hInstance = inst;
    wc.lpszClassName = L"LunaControlOverlay";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    OvCfg c = OvCfgCopy();
    int sw = GetSystemMetrics(SM_CXSCREEN);
    g_ovHwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TRANSPARENT |
            WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        wc.lpszClassName, L"LunaControl Overlay", WS_POPUP,
        0, c.topOffset, sw, OvTopHeight(c), nullptr, nullptr,
        inst, nullptr);
    if (!g_ovHwnd) {
        Log("overlay window create failed err=%lu", GetLastError());
        return 1;
    }
    Log("overlay thread window created enabled=%d layout=%d",
        c.enabled ? 1 : 0, c.layout);
    SetTimer(g_ovHwnd, 1, 500, nullptr);
    OvTick(g_ovHwnd);
    OvApplyWindow(g_ovHwnd);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    KillTimer(g_ovHwnd, 1);
    g_ovHwnd = nullptr;
    return 0;
}

// Main-thread side: config changes, UI sync, hotkey ownership.
static void OvRefreshUi() {
    OvCfg c = OvCfgCopy();
    for (int i = 0; i < OVB_COUNT; i++)
        if (g_hOvBlock[i])
            SendMessageW(g_hOvBlock[i], BM_SETCHECK,
                         c.blocks[i] ? BST_CHECKED : BST_UNCHECKED, 0);
    for (int i = 0; i < 3; i++)
        if (g_hOvLayout[i]) InvalidateRect(g_hOvLayout[i], nullptr, TRUE);
    for (int i = 0; i < 5; i++)
        if (g_hOvPalette[i]) InvalidateRect(g_hOvPalette[i], nullptr, TRUE);
    for (int i = 0; i < 3; i++)
        if (g_hOvFsrc[i]) InvalidateRect(g_hOvFsrc[i], nullptr, TRUE);
    for (int i = 0; i < 2; i++)
        if (g_hOvStyle[i]) InvalidateRect(g_hOvStyle[i], nullptr, TRUE);
    if (g_hOvFont) {
        SendMessageW(g_hOvFont, TBM_SETPOS, TRUE, c.fontSize);
        wchar_t fb[16]; swprintf(fb, 16, L"%d", c.fontSize);
        if (g_hOvFontVal) SetWindowTextW(g_hOvFontVal, fb);
    }
    if (g_hOvAlerts)
        SendMessageW(g_hOvAlerts, BM_SETCHECK,
                     c.alerts ? BST_CHECKED : BST_UNCHECKED, 0);
    if (g_hOvBatTime)
        SendMessageW(g_hOvBatTime, BM_SETCHECK,
                     c.batTime ? BST_CHECKED : BST_UNCHECKED, 0);
    if (g_hOvBg)
        SendMessageW(g_hOvBg, BM_SETCHECK,
                     c.bgPlate ? BST_CHECKED : BST_UNCHECKED, 0);
    if (g_hOvBgTransp) {
        SendMessageW(g_hOvBgTransp, TBM_SETPOS, TRUE, c.bgTransparency);
        wchar_t db[16]; swprintf(db, 16, L"%d%%", c.bgTransparency);
        if (g_hOvBgVal) SetWindowTextW(g_hOvBgVal, db);
    }
    if (g_hOvOutline)
        SendMessageW(g_hOvOutline, BM_SETCHECK,
                     c.textOutline ? BST_CHECKED : BST_UNCHECKED, 0);
    if (g_hOvInfo) {
        int effLayout = OvEffectiveLayout(c);
        const wchar_t* layoutName = effLayout == 0 ? T(L"сверху") :
              effLayout == 1 ? T(L"слева") : T(L"выкл");
        const wchar_t* styleName = c.style == 1 ? L"Steam Deck"
                                                : T(L"классический");
        wchar_t b[256];
        if (!c.enabled)
            swprintf(b, 256, T(L"Оверлей выключен"));
        else
            swprintf(b, 256, c.style == 1
                ? T(L"Оверлей: %s · стиль %s · Ctrl+Alt+O — сверху ↔ выключен")
                : T(L"Оверлей: %s · стиль %s · Ctrl+Alt+O — сверху → слева → выключен"),
                     layoutName, styleName);
        SetWindowTextW(g_hOvInfo, b);
    }
}
static bool g_ovHotkeyReg = false;
static void OvApplyState(const char* why) {
    OvCfg c = OvCfgCopy();
    OvSaveConfig();
    // Ctrl+Alt+O cycles top -> left -> off -> top, so it is
    // registered once and kept even while off (v2.9.0: one
    // control, no separate enable checkbox to turn it back
    // on). Unregister+register on every apply could drop the
    // key (v1.1 audit), so register only once. If registration
    // fails another program holds the key: warn in status,
    // buttons/Legion still work.
    if (g_hwnd && !g_ovHotkeyReg) {
        if (RegisterHotKey(g_hwnd, 3, MOD_CONTROL | MOD_ALT, 'O')) {
            g_ovHotkeyReg = true;
            Log("overlay hotkey Ctrl+Alt+O registered");
        } else {
            Log("overlay RegisterHotKey Ctrl+Alt+O failed err=%lu "
                "(another program may hold it)", GetLastError());
            SetStatus(T(T(L"Ctrl+Alt+O занята другой программой — кнопки раскладки работают")));
        }
    }
    if (g_ovHwnd) PostMessageW(g_ovHwnd, WM_OV_APPLY, 0, 0);
    OvRefreshUi();
    Log("overlay apply (%s) enabled=%d layout=%d effLayout=%d classicLayout=%d style=%d", why,
        c.enabled ? 1 : 0, c.layout, OvEffectiveLayout(c),
        c.classicLayout, c.style);
}
static void OvSetEnabled(bool on) {
    AcquireSRWLockExclusive(&g_ovLock);
    g_ov.enabled = on;
    // Enabling must show something: if layout was left at hidden,
    // come back on top instead of silently staying invisible.
    if (on && g_ov.layout == 2) g_ov.layout = g_ov.classicLayout;
    ReleaseSRWLockExclusive(&g_ovLock);
    OvApplyState("enable toggle");
    SetStatus(on ? T(L"Оверлей включён") : T(L"Оверлей выключен"));
}
static void OvSetLayout(int layout) {
    if (layout < 0 || layout > 2) return;
    AcquireSRWLockExclusive(&g_ovLock);
    if (layout == 1 && g_ov.style == 1) {
        // v2.6.5/v2.6.6: Deck has no left bar; an explicit
        // Left press means the classic left column.
        g_ov.style = 0;
        g_ov.layout = 1;
        g_ov.classicLayout = 1;
        Log("overlay style -> 0 (classic, left layout pressed)");
    } else if (layout == 0 && g_ov.style == 1) {
        // Deck Top only un-hides the bar; the preserved
        // classic top/left choice must not be overwritten.
        if (g_ov.layout == 2) g_ov.layout = g_ov.classicLayout;
    } else if (layout == 2) {
        // v2.9.0: third state is a real off, not hidden-but-
        // enabled. classicLayout keeps top/left for return.
        g_ov.enabled = false;
        g_ov.layout = g_ov.classicLayout;
    } else {
        g_ov.layout = layout;
        g_ov.classicLayout = layout;
    }
    if (layout != 2) g_ov.enabled = true;
    // Buttons/hotkey/Legion all go through OvApplyState, so
    // highlight/ini/window stay in sync.
    int effLayout = OvEffectiveLayout(g_ov);
    ReleaseSRWLockExclusive(&g_ovLock);
    OvApplyState("layout button");
    SetStatus(layout == 2 ? T(L"Оверлей выключен") :
              effLayout == 0 ? T(L"Оверлей сверху") :
                               T(L"Оверлей слева"));
}
static void OvSetStyle(int style) { // v2.6.5
    if (style < 0 || style > 1) return;
    AcquireSRWLockExclusive(&g_ovLock);
    g_ov.style = style;
    g_ov.enabled = true; // picking a style shows it
    // v2.6.6: un-hide to the preserved classic layout;
    // Deck still renders on top via OvEffectiveLayout.
    if (g_ov.layout == 2) g_ov.layout = g_ov.classicLayout;
    ReleaseSRWLockExclusive(&g_ovLock);
    OvApplyState("style button");
    SetStatus(style == 1 ? T(L"Стиль оверлея: Steam Deck")
                         : T(L"Стиль оверлея: классический"));
    Log("overlay style -> %d (0 classic, 1 steam deck)", style);
}
static bool OvCycleLayout(const char* src) {
    // v2.9.0: one cycle top -> left -> off -> top (Deck bar:
    // top -> off -> top, it has no left). Off is a real
    // disable; classicLayout remembers top/left.
    OvCfg c = OvCfgCopy();
    if (!c.enabled) {
        OvSetLayout(0);
        Log("overlay cycle (%s): off -> top", src);
        return true;
    }
    int eff = OvEffectiveLayout(c);
    if (eff == 0 && c.style == 0) {
        OvSetLayout(1);
        Log("overlay cycle (%s): top -> left", src);
    } else {
        OvSetLayout(2);
        Log("overlay cycle (%s): -> off", src);
    }
    return true;
}
// Legion overlay action / any toggle: embedded only; enabling
// it when off, otherwise cycling top -> left -> hidden.
static void OvToggleEmbedded(const char* src) {
    OvCycleLayout(src); // v2.9.0: off -> top -> left -> off
}
// v2.8.0 point 1: tile cycle enable(top) -> top -> left ->
// disable. The last step really disables (enabled=0), it does
// not park the overlay in hidden-but-active layout.
static void OvTileToggle() {
    OvCfg c = OvCfgCopy();
    const char* step = "";
    if (!c.enabled) { OvSetLayout(0); step = "enable-top"; }
    else if (OvEffectiveLayout(c) == 0) { OvSetLayout(1); step = "left"; }
    else { OvSetEnabled(false); step = "disable"; }
    OvCfg n = OvCfgCopy();
    Log("overlay tile cycle step=%s enabled=%d layout=%d effLayout=%d",
        step, n.enabled ? 1 : 0, n.layout, OvEffectiveLayout(n));
}
static void OvSetAlerts(bool on) {
    AcquireSRWLockExclusive(&g_ovLock);
    g_ov.alerts = on;
    ReleaseSRWLockExclusive(&g_ovLock);
    OvApplyState("alerts toggle");
    SetStatus(on ? T(L"Подсветка предупреждений оверлея включена")
                 : T(L"Подсветка предупреждений оверлея выключена"));
    Log("overlay alerts -> %d", on ? 1 : 0);
}
static void OvSetBatTime(bool on) {
    AcquireSRWLockExclusive(&g_ovLock);
    g_ov.batTime = on;
    ReleaseSRWLockExclusive(&g_ovLock);
    OvApplyState("battery time toggle");
    SetStatus(on ? T(L"Время батареи в оверлее включено")
                 : T(L"Время батареи в оверлее выключено"));
    Log("overlay battery time -> %d", on ? 1 : 0);
}
// v2.9.0: classic overlay readability on light backgrounds:
// translucent dark plate and/or text outline, independent
// toggles; the Steam Deck bar keeps its own background.
static void OvSetBgPlate(bool on) {
    AcquireSRWLockExclusive(&g_ovLock);
    g_ov.bgPlate = on;
    ReleaseSRWLockExclusive(&g_ovLock);
    OvApplyState("bg plate toggle");
    SetStatus(on ? T(L"Подложка оверлея включена")
                 : T(L"Подложка оверлея выключена"));
    Log("overlay bg_plate -> %d", on ? 1 : 0);
}
static void OvSetBgTransparency(int pct) {
    // Honest transparency: 0% = opaque plate, 90% = barely
    // there (the old density range 10..100 inverted).
    if (pct < 0) pct = 0;
    if (pct > 90) pct = 90;
    AcquireSRWLockExclusive(&g_ovLock);
    g_ov.bgTransparency = pct;
    ReleaseSRWLockExclusive(&g_ovLock);
    OvApplyState("bg transparency");
    wchar_t b[64];
    swprintf(b, 64, T(L"Прозрачность фона оверлея: %d%%"), pct);
    SetStatus(b);
    Log("overlay bg_transparency -> %d", pct);
}
static void OvSetTextOutline(bool on) {
    AcquireSRWLockExclusive(&g_ovLock);
    g_ov.textOutline = on;
    ReleaseSRWLockExclusive(&g_ovLock);
    OvApplyState("text outline toggle");
    SetStatus(on ? T(L"Обводка текста оверлея включена")
                 : T(L"Обводка текста оверлея выключена"));
    Log("overlay text_outline -> %d", on ? 1 : 0);
}
static void OvSetBlock(int idx, bool on) {
    if (idx < 0 || idx >= OVB_COUNT) return;
    AcquireSRWLockExclusive(&g_ovLock);
    g_ov.blocks[idx] = on;
    ReleaseSRWLockExclusive(&g_ovLock);
    OvApplyState("block toggle");
    wchar_t b[96];
    swprintf(b, 96, T(L"Блок %s %s"), OV_BLOCK_LABELS[idx],
             on ? T(L"показывается") : T(L"скрыт"));
    SetStatus(b);
}
static void OvPreset(int idx) {
    // 0 Полный, 1 Минимум (FPS+PWR+FAN),
    // 2 Температуры (CPU/GPU/VR/FAN), 3 Только FPS
    bool want[OVB_COUNT] = {};
    const wchar_t* name = L"";
    switch (idx) {
        case 0:
            for (int i = 0; i < OVB_COUNT; i++) want[i] = true;
            name = T(L"Полный"); break;
        case 1:
            want[OVB_FPS] = want[OVB_PWR] = want[OVB_FAN] = true;
            name = T(L"Минимум"); break;
        case 2:
            want[OVB_PWRT] = want[OVB_CPU] = want[OVB_GPU] =
                want[OVB_VR] = want[OVB_FAN] = true;
            name = T(L"Температуры"); break;
        default:
            want[OVB_FPS] = true;
            name = T(L"Только FPS"); break;
    }
    AcquireSRWLockExclusive(&g_ovLock);
    for (int i = 0; i < OVB_COUNT; i++) g_ov.blocks[i] = want[i];
    g_ov.enabled = true;
    if (g_ov.layout == 2) g_ov.layout = g_ov.classicLayout;
    ReleaseSRWLockExclusive(&g_ovLock);
    OvApplyState("preset");
    wchar_t b[96];
    swprintf(b, 96, T(L"Пресет оверлея: %s"), name);
    SetStatus(b);
    Log("overlay preset %d applied", idx);
}
static void OvSetFontSize(int px) {
    if (px < 10) px = 10;
    if (px > 24) px = 24;
    AcquireSRWLockExclusive(&g_ovLock);
    g_ov.fontSize = px;
    ReleaseSRWLockExclusive(&g_ovLock);
    OvApplyState("font size");
    wchar_t b[64];
    swprintf(b, 64, T(L"Размер шрифта оверлея: %d"), px);
    SetStatus(b);
    Log("overlay font size -> %d", px);
}
static void OvSetFrameSource(int src) {
    if (src < 0 || src > 2) return;
    {
        AcquireSRWLockExclusive(&g_ovLock);
        g_ov.frameSource = src;
        ReleaseSRWLockExclusive(&g_ovLock);
    }
    Log("overlay frame source -> %d (0 own ETW, 1 RTSS, 2 auto)", src);
    if (src == 1) FrameCaptureStop("frame source RTSS");
    else FrameCaptureEnsure();
    OvApplyState("frame source");
    OvRefreshUi();
    SetStatus(src == 0
        ? T(L"Источник кадров: свой (ETW)")
        : src == 1 ? T(L"Источник кадров: RTSS")
                   : T(L"Источник кадров: авто (свой, при недоступности RTSS)"));
}
static void OvSetPalette(int idx) {
    // 0 Классика 1 Неон 2 Пастель 3 Монохром 4 Тёплая
    struct Pal { COLORREF fps, cpu, gpu, ram, vram, fan, pwr, bat, lim; };
    static const Pal pals[5] = {
        {RGB(120,255,140), RGB(80,220,255), RGB(255,160,80),
         RGB(255,220,90), RGB(255,140,200), RGB(255,255,255),
         RGB(255,255,255), RGB(255,255,255), RGB(255,255,255)},
        {RGB(0,255,120), RGB(0,240,255), RGB(255,40,200),
         RGB(255,240,0), RGB(180,80,255), RGB(0,255,255),
         RGB(255,255,255), RGB(0,255,160), RGB(255,180,0)},
        {RGB(170,230,180), RGB(160,210,240), RGB(245,200,170),
         RGB(245,230,170), RGB(240,190,220), RGB(235,235,235),
         RGB(235,235,235), RGB(235,235,235), RGB(235,235,235)},
        {RGB(255,255,255), RGB(220,220,220), RGB(200,200,200),
         RGB(190,190,190), RGB(175,175,175), RGB(255,255,255),
         RGB(255,255,255), RGB(220,220,220), RGB(200,200,200)},
        {RGB(255,210,110), RGB(255,180,90), RGB(255,120,70),
         RGB(255,230,150), RGB(255,150,130), RGB(255,240,220),
         RGB(255,240,220), RGB(255,220,170), RGB(255,200,120)},
    };
    static const wchar_t* names[5] = {L"Классика", L"Неон",
        L"Пастель", L"Монохром", L"Тёплая"};
    if (idx < 0 || idx > 4) return;
    AcquireSRWLockExclusive(&g_ovLock);
    g_ov.palette = idx;
    g_ov.colFps = pals[idx].fps; g_ov.colCpu = pals[idx].cpu;
    g_ov.colGpu = pals[idx].gpu; g_ov.colRam = pals[idx].ram;
    g_ov.colVram = pals[idx].vram; g_ov.colFan = pals[idx].fan;
    g_ov.colPwr = pals[idx].pwr; g_ov.colBat = pals[idx].bat;
    g_ov.colLim = pals[idx].lim;
    ReleaseSRWLockExclusive(&g_ovLock);
    OvApplyState("palette");
    wchar_t b[80];
    swprintf(b, 80, T(T(L"Палитра оверлея: %s")), T(names[idx]));
    SetStatus(b);
    Log("overlay palette -> %d", idx);
}
// WMI cache update on the main thread (existing connection).
// RefreshStats already reads fan/VR/mode for the panel header;
// this adds the LIM limits and covers panel-hidden time.
static void OvCacheStats(long cpu, long gpu, long vr, long rpm, long mode) {
    if (cpu > 0 && cpu < 130) g_ovCpuTemp = cpu;
    if (gpu > 0 && gpu < 130) g_ovGpuTemp = gpu;
    if (rpm >= 0) g_ovFan = rpm;
    if (vr > 0) g_ovVr = vr;
    if (mode == 1 || mode == 2 || mode == 3 || mode == 255)
        g_ovLimMode = mode;
}
static void OvUpdateWmiCache() {
    static ULONGLONG last = 0;
    OvCfg c = OvCfgCopy();
    if (!c.enabled || c.layout == 2) return;
    // v1.9.6: keep the battery estimate sampling while the
    // panel is hidden but the overlay BAT block is shown
    // (BattSample itself throttles to one read per 2 s).
    if (c.blocks[OVB_BAT]) { BattSample(false); OvPublishBatt(); }
    ULONGLONG now = GetTickCount64();
    if (now - last < 2000) return;
    last = now;
    if (c.blocks[OVB_FAN]) {
        long rpm = GetFeature(ID_FAN_RPM);
        if (rpm >= 0) g_ovFan = rpm;
    }
    if (c.blocks[OVB_VR]) {
        long vr = GetFeature(ID_VR_TEMP);
        if (vr > 0) g_ovVr = vr;
    }
    if (c.blocks[OVB_LIM]) {
        long mode = GetMode();
        if (mode == 1 || mode == 2 || mode == 3 || mode == 255) {
            unsigned long mm = mode == 255 ? 0xFF : (unsigned long)mode;
            long spl = GetFeature(0x01020000 | (mm << 8));
            long sppt = GetFeature(0x01010000 | (mm << 8));
            long fppt = GetFeature(0x01030000 | (mm << 8));
            if (spl > 0 && sppt > 0 && fppt > 0) {
                g_ovLimMode = mode; g_ovLimSpl = spl;
                g_ovLimSppt = sppt; g_ovLimFppt = fppt;
            }
        }
    }
}
static void OvInit(HINSTANCE inst) {
    OvLoadConfig();
    g_ovStop = false;
    g_ovThread = CreateThread(nullptr, 0, OvThreadProc,
                              (LPVOID)inst, 0, nullptr);
    CreateThread(nullptr, 0, OvPingThread, nullptr, 0, nullptr);
    Log("overlay init thread ok=%d", g_ovThread ? 1 : 0);
    // Give the thread a moment to create its window so the
    // first apply/hotkey state lands on a real HWND.
    for (int i = 0; i < 50 && !g_ovHwnd; i++) Sleep(10);
    OvApplyState("startup");
    OvUpdateWmiCache();
}
static void OvShutdown() {
    FrameCaptureStop("shutdown");
    g_ovStop = true;
    if (g_hwnd) UnregisterHotKey(g_hwnd, 3);
    if (g_ovHwnd) PostMessageW(g_ovHwnd, WM_CLOSE, 0, 0);
    if (g_ovThread) {
        WaitForSingleObject(g_ovThread, 2000);
        CloseHandle(g_ovThread);
        g_ovThread = nullptr;
    }
    Log("overlay shutdown done");
}

// ---------- self-check (v2.7.2, auto-fix v2.7.3) ----------
// Background startup check of every subsystem the program
// uses, so a broken piece is found before the user runs
// into it. v2.7.3: a non-optional subsystem that is really
// unavailable is repaired on the spot (WMI/ADLX/PDH/ETW
// re-init, HID listener restart, panel
// re-dock, autostart reconcile, Bluetooth adapter recovery,
// battery/display/sound/Wi-Fi re-read) and re-checked; only
// then is it reported. Never blocks the panel, never
// rewrites user settings, never turns Bluetooth/Wi-Fi on
// when the user turned them off. RTSS stays optional: warn
// only, no fix. Result: "selfcheck ..." and
// "selfcheck fix ..." lines in the log with numbers and a
// short summary in Advanced; button re-runs it.
struct SelfCheckItem {
    const char* logName;
    const wchar_t* nameRu;
    int state; // 0 ok, 1 warn (optional/degraded), 2 fail
    int fix;   // v2.7.3: 0 no fix needed/tried, 1 auto-fixed,
               // 2 fix attempted, still unavailable
    std::string detail; // v2.7.4: same numbers as the log line,
                        // shown in the Advanced description
    bool optional = false; // v2.7.4: RTSS only; never a signal
};
// v2.7.4: a problem worth signalling is a non-optional
// subsystem that failed or whose auto-fix did not take.
// Optional RTSS warn is explicitly not a signal.
static bool SelfCheckIsProblem(const SelfCheckItem& it) {
    return !it.optional && (it.state == 2 || it.fix == 2);
}
static SRWLOCK g_selfLock = SRWLOCK_INIT;
static std::vector<SelfCheckItem> g_selfItems;
static volatile LONG g_selfRunning = 0;
static volatile LONG g_selfDone = 0;
static HWND g_hSelfCheckInfo = nullptr;
static HWND g_hRestartAdmin = nullptr; // v2.7.6
static void ApplyAppearanceLayout(); // v2.7.5 fit summary height
static HWND g_hSelfWarn = nullptr; // v2.7.4 header signal
static int g_selfProblemCount = 0; // v2.7.4, UI thread
static std::string g_selfNotifiedKey; // v2.7.4 balloon dedup
static void SelfCheckRecord(const char* logName, const wchar_t* nameRu,
                            int state, const std::string& detail,
                            int fix = 0) {
    Log("selfcheck %s %s %s%s", logName,
        state == 0 ? "ok" : state == 1 ? "warn" : "FAIL",
        detail.c_str(),
        fix == 1 ? " fixed=1" : fix == 2 ? " fixFailed=1" : "");
    AcquireSRWLockExclusive(&g_selfLock);
    g_selfItems.push_back({logName, nameRu, state, fix, detail,
                           strcmp(logName, "rtss") == 0});
    ReleaseSRWLockExclusive(&g_selfLock);
}
// v2.7.3: every auto-fix attempt is logged with its result,
// so the log shows what was repaired and what honestly was not.
static void ScFixLog(const char* logName, const char* action,
                     bool ok, const std::string& detail) {
    Log("selfcheck fix %s action=%s ok=%d %s", logName, action,
        ok ? 1 : 0, detail.c_str());
}
static std::string ScFmt(const char* fmt, ...) {
    char b[256];
    va_list ap; va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    return b;
}
// Own WMI connection on the self-check thread (MTA): the main
// connection lives in the UI apartment, and firmware/brightness
// reads must not block or cross apartments.
static IWbemServices* ScWmiConnect() {
    IWbemLocator* loc = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_WbemLocator, nullptr,
        CLSCTX_INPROC_SERVER, IID_IWbemLocator, (void**)&loc);
    if (FAILED(hr) || !loc) {
        Log("selfcheck wmi locator hr=0x%08lX", (unsigned long)hr);
        return nullptr;
    }
    IWbemServices* svc = nullptr;
    BSTR ns = SysAllocString(L"ROOT\\WMI");
    hr = loc->ConnectServer(ns, nullptr, nullptr, nullptr, 0,
                            nullptr, nullptr, &svc);
    SysFreeString(ns); loc->Release();
    if (FAILED(hr) || !svc) {
        Log("selfcheck wmi connect hr=0x%08lX", (unsigned long)hr);
        return nullptr;
    }
    CoSetProxyBlanket(svc, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE,
        nullptr, RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE,
        nullptr, EOAC_NONE);
    return svc;
}
static std::wstring ScWmiInstancePath(IWbemServices* svc,
                                      const wchar_t* cls) {
    std::wstring q = std::wstring(L"SELECT * FROM ") + cls;
    BSTR lang = SysAllocString(L"WQL"), bq = SysAllocString(q.c_str());
    IEnumWbemClassObject* en = nullptr;
    HRESULT hr = svc->ExecQuery(lang, bq, WBEM_FLAG_FORWARD_ONLY,
                                nullptr, &en);
    SysFreeString(lang); SysFreeString(bq);
    std::wstring path;
    if (SUCCEEDED(hr) && en) {
        IWbemClassObject* o = nullptr; ULONG got = 0;
        if (SUCCEEDED(en->Next(3000, 1, &o, &got)) && got && o) {
            VARIANT v; VariantInit(&v);
            if (SUCCEEDED(o->Get(L"__PATH", 0, &v, nullptr, nullptr)) &&
                v.vt == VT_BSTR && v.bstrVal)
                path = v.bstrVal;
            VariantClear(&v); o->Release();
        }
        en->Release();
    }
    return path;
}
static long ScWmiCallLong(IWbemServices* svc, const std::wstring& path,
                          const wchar_t* cls, const wchar_t* method,
                          const wchar_t* inName, long inVal,
                          const wchar_t* outName, HRESULT* hrOut) {
    if (hrOut) *hrOut = E_FAIL;
    if (!svc || path.empty()) return -1;
    IWbemClassObject* classObj = nullptr;
    BSTR cn = SysAllocString(cls);
    HRESULT hr = svc->GetObject(cn, 0, nullptr, &classObj, nullptr);
    SysFreeString(cn);
    if (FAILED(hr) || !classObj) { if (hrOut) *hrOut = hr; return -1; }
    IWbemClassObject* inDef = nullptr;
    classObj->GetMethod(method, 0, &inDef, nullptr);
    IWbemClassObject* in = nullptr;
    if (inDef) inDef->SpawnInstance(0, &in);
    if (in && inName) {
        VARIANT v; VariantInit(&v); v.vt = VT_I4; v.lVal = inVal;
        if (FAILED(in->Put(inName, 0, &v, 0))) {
            v.vt = VT_UI4; v.ulVal = (unsigned long)inVal;
            in->Put(inName, 0, &v, 0);
        }
    }
    IWbemClassObject* out = nullptr;
    BSTR mn = SysAllocString(method);
    hr = svc->ExecMethod((BSTR)path.c_str(), mn, 0, nullptr, in,
                         &out, nullptr);
    SysFreeString(mn);
    long val = -1;
    if (out && outName) {
        VARIANT d; VariantInit(&d);
        if (SUCCEEDED(out->Get(outName, 0, &d, nullptr, nullptr))) {
            if (d.vt == VT_I4) val = d.lVal;
            else if (d.vt == VT_UI4) val = (long)d.ulVal;
            else if (d.vt == VT_I2) val = d.iVal;
            else if (d.vt == VT_UI1) val = d.bVal;
        }
        VariantClear(&d);
    }
    if (out) out->Release();
    if (in) in->Release();
    if (inDef) inDef->Release();
    classObj->Release();
    if (hrOut) *hrOut = hr;
    return SUCCEEDED(hr) ? val : -1;
}
static int ScWmiBrightness(IWbemServices* svc) {
    if (!svc) return -1;
    BSTR lang = SysAllocString(L"WQL");
    BSTR q = SysAllocString(L"SELECT * FROM WmiMonitorBrightness");
    IEnumWbemClassObject* en = nullptr;
    HRESULT hr = svc->ExecQuery(lang, q, WBEM_FLAG_FORWARD_ONLY,
                                nullptr, &en);
    SysFreeString(lang); SysFreeString(q);
    int val = -1;
    if (SUCCEEDED(hr) && en) {
        IWbemClassObject* o = nullptr; ULONG got = 0;
        if (SUCCEEDED(en->Next(3000, 1, &o, &got)) && got && o) {
            VARIANT v; VariantInit(&v);
            if (SUCCEEDED(o->Get(L"CurrentBrightness", 0, &v,
                                 nullptr, nullptr))) {
                if (v.vt == VT_UI1) val = v.bVal;
                else if (v.vt == VT_I4) val = (int)v.lVal;
                else if (v.vt == VT_UI4) val = (int)v.ulVal;
            }
            VariantClear(&v); o->Release();
        }
        en->Release();
    }
    return val;
}
static DWORD WINAPI SelfCheckProc(LPVOID param) {
    bool manual = param != nullptr;
    ULONGLONG t0 = GetTickCount64();
    if (!manual) { // let subsystems settle after startup
        for (int i = 0; i < 25 && !g_quitting; i++) Sleep(100);
    }
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    AcquireSRWLockExclusive(&g_selfLock);
    g_selfItems.clear();
    ReleaseSRWLockExclusive(&g_selfLock);
    InterlockedExchange(&g_selfDone, 0);
    Log("selfcheck start manual=%d admin=%d", manual ? 1 : 0,
        IsUserAnAdmin() ? 1 : 0);
    // 0. Administrator rights (v2.7.6). Proven by
    //    FirmwareDiag on two systems: Lenovo firmware WMI
    //    answers only an elevated process (unelevated the
    //    query returns hr=0x80041003 and the methods
    //    hr=0x80004005); no Lenovo service is needed.
    //    No auto-fix: UAC needs the user, so Advanced has
    //    a "Restart as administrator" button and the
    //    firmware description below says so honestly.
    bool isAdmin = IsUserAnAdmin() != FALSE;
    SelfCheckRecord("admin", L"Права администратора",
        isAdmin ? 0 : 2,
        ScFmt("admin=%d%s", isAdmin ? 1 : 0,
              isAdmin ? "" : " firmware requires administrator"));
    int dockNeeded = 0;

    // 1. Lenovo firmware WMI: mode + temps + fan, live read.
    //    Fix: drop the connection and reconnect WMI, re-read.
    IWbemServices* svc = ScWmiConnect();
    {
        auto readFw = [&](long& mode, long& cpu, long& gpu, long& fan,
                          HRESULT& hrMode, HRESULT& hrCpu,
                          bool& gzOk, bool& othOk) {
            std::wstring gz = svc ? ScWmiInstancePath(svc, L"LENOVO_GAMEZONE_DATA") : L"";
            std::wstring oth = svc ? ScWmiInstancePath(svc, L"LENOVO_OTHER_METHOD") : L"";
            gzOk = !gz.empty(); othOk = !oth.empty();
            hrMode = E_FAIL; hrCpu = E_FAIL;
            mode = ScWmiCallLong(svc, gz, L"LENOVO_GAMEZONE_DATA",
                L"GetSmartFanMode", nullptr, 0, L"Data", &hrMode);
            cpu = ScWmiCallLong(svc, oth, L"LENOVO_OTHER_METHOD",
                L"GetFeatureValue", L"IDs", (long)ID_CPU_TEMP, L"value", &hrCpu);
            gpu = ScWmiCallLong(svc, oth, L"LENOVO_OTHER_METHOD",
                L"GetFeatureValue", L"IDs", (long)ID_GPU_TEMP, L"value", nullptr);
            fan = ScWmiCallLong(svc, oth, L"LENOVO_OTHER_METHOD",
                L"GetFeatureValue", L"IDs", (long)ID_FAN_RPM, L"value", nullptr);
            return svc && gzOk && othOk &&
                   (mode == 1 || mode == 2 || mode == 3 || mode == 255) &&
                   cpu > 0 && cpu < 130;
        };
        long mode, cpu, gpu, fan; HRESULT hrMode, hrCpu;
        bool gzOk, othOk;
        bool ok = readFw(mode, cpu, gpu, fan, hrMode, hrCpu, gzOk, othOk);
        int fix = 0;
        if (!ok && !g_quitting) {
            if (svc) { svc->Release(); svc = nullptr; }
            Sleep(300);
            svc = ScWmiConnect();
            ok = readFw(mode, cpu, gpu, fan, hrMode, hrCpu, gzOk, othOk);
            fix = ok ? 1 : 2;
            ScFixLog("firmware", "wmi-reconnect", ok,
                ScFmt("svc=%d mode=%ld cpu=%ldC hrMode=0x%08lX hrCpu=0x%08lX",
                      svc ? 1 : 0, mode, cpu,
                      (unsigned long)hrMode, (unsigned long)hrCpu));
        }
        SelfCheckRecord("firmware", L"Прошивка Lenovo", ok ? 0 : 2,
            ScFmt("svc=%d gamezone=%d other=%d mode=%ld cpu=%ldC gpu=%ldC fan=%ldrpm hrMode=0x%08lX hrCpu=0x%08lX admin=%d%s",
                  svc ? 1 : 0, gzOk ? 1 : 0, othOk ? 1 : 0,
                  mode, cpu, gpu, fan,
                  (unsigned long)hrMode, (unsigned long)hrCpu,
                  isAdmin ? 1 : 0,
                  (!ok && !isAdmin)
                      ? " reason=no-admin firmware requires administrator"
                      : ""), fix);
    }
    // 2. ADLX GPU sensors. Fix: clear the retry gate and
    //    re-initialise ADLX once.
    {
        bool ok = AdlxInit() && g_adlxOk;
        int fix = 0;
        if (!ok && !g_quitting) {
            g_adlxTried = false; g_adlxRetryAt = 0;
            ok = AdlxInit() && g_adlxOk;
            fix = ok ? 1 : 2;
            ScFixLog("adlx", "reinit", ok,
                ScFmt("vramTotal=%.0fMB", g_adlxVramTotalMb));
        }
        SelfCheckRecord("adlx", L"Датчики GPU (ADLX)", ok ? 0 : 1,
            ScFmt("ok=%d vramTotal=%.0fMB%s", ok ? 1 : 0,
                  g_adlxVramTotalMb,
                  ok ? "" : " fallback=pdh-load+firmware-temp"), fix);
    }
    // 3. Windows PDH counters. Fix: reopen the query when it
    //    never opened, or re-add the missing counters in place.
    {
        auto pdhOk = []() { return g_pdhQuery && g_pdhCpuLoad; };
        bool ok = PdhInit() && pdhOk();
        int fix = 0;
        if (!ok && !g_quitting) {
            if (!g_pdhQuery) {
                g_pdh.tried = false;
                ok = PdhInit() && pdhOk();
            } else if (g_pdh.AddEnglishCounter) {
                auto add = [&](const wchar_t* path, HANDLE& out) {
                    if (out) return;
                    PDH_STATUS_L st = g_pdh.AddEnglishCounter(
                        g_pdhQuery, path, 0, &out);
                    if (st != 0) out = nullptr;
                };
                add(L"\\Processor(_Total)\\% Processor Time", g_pdhCpuLoad);
                add(L"\\Processor Information(_Total)\\Processor Frequency",
                    g_pdhCpuFreq);
                add(L"\\GPU Engine(*)\\Utilization Percentage", g_pdhGpuEngine);
                add(L"\\GPU Adapter Memory(*)\\Dedicated Usage", g_pdhGpuDed);
                add(L"\\GPU Adapter Memory(*)\\Shared Usage", g_pdhGpuShr);
                if (g_pdh.CollectQueryData)
                    g_pdh.CollectQueryData(g_pdhQuery);
                ok = pdhOk();
            }
            fix = ok ? 1 : 2;
            ScFixLog("pdh", "reopen-counters", ok,
                ScFmt("query=%d cpuLoad=%d cpuFreq=%d gpuEngine=%d gpuMem=%d",
                      g_pdhQuery ? 1 : 0, g_pdhCpuLoad ? 1 : 0,
                      g_pdhCpuFreq ? 1 : 0, g_pdhGpuEngine ? 1 : 0,
                      g_pdhGpuDed ? 1 : 0));
        }
        SelfCheckRecord("pdh", L"Счётчики Windows", ok ? 0 : 1,
            ScFmt("ok=%d cpuLoad=%d cpuFreq=%d gpuEngine=%d gpuMem=%d",
                  ok ? 1 : 0, g_pdhCpuLoad ? 1 : 0,
                  g_pdhCpuFreq ? 1 : 0, g_pdhGpuEngine ? 1 : 0,
                  g_pdhGpuDed ? 1 : 0), fix);
    }
    // 4. ETW frame capture. Fix: stop the dead session and
    //    start a fresh one; RTSS frames stay the runtime
    //    fallback while ETW is down (ini unchanged).
    {
        bool ok = FrameCaptureEnsure() && g_frameEtwOk;
        int fix = 0;
        if (!ok && !g_quitting) {
            FrameCaptureStop("selfcheck fix");
            g_frameRetryAt = 0;
            ok = FrameCaptureEnsure() && g_frameEtwOk;
            fix = ok ? 1 : 2;
            ScFixLog("frames-etw", "restart-session", ok,
                ScFmt("etwOk=%ld rtssShared=%d", g_frameEtwOk,
                      RtssSharedMemoryOk() ? 1 : 0));
        }
        size_t procs = 0;
        AcquireSRWLockShared(&g_frameLock);
        procs = g_frameProcs.size();
        ReleaseSRWLockShared(&g_frameLock);
        int src = OvCfgCopy().frameSource;
        bool rtssUp = RtssSharedMemoryOk();
        SelfCheckRecord("frames-etw", L"Захват кадров (ETW)",
            ok ? 0 : (rtssUp ? 1 : 2),
            ScFmt("ok=%d procs=%zu frameSource=%d rtssShared=%d%s",
                  ok ? 1 : 0, procs, src, rtssUp ? 1 : 0,
                  (!ok && rtssUp)
                      ? " fallback=rtss-frames-runtime (ini unchanged)"
                      : ""), fix);
    }
    // 6. Controllers HID stream. Criterion: reports flowing
    //    (open=1, reports1s>0) is ok; device open but no
    //    reports in the 1 s window is sleep/idle, not a
    //    failure — the pads stop sending reports when they
    //    sleep after idle, while the HID handle stays open
    //    (2027-01-01: open=1 reports1s=0 total=17, after
    //    button presses reports1s=41). There is no safe wake
    //    request in the listener (it only reads reports), so
    //    sleep is an honest warn: press a button. Fail stays
    //    for a device that does not open at all. Fix for
    //    not-open: start the listener if it is not running;
    //    a running listener reopens the device itself with
    //    backoff, so give it a bounded extra window.
    {
        auto measure = [&]() {
            LONG r0 = g_legionReports;
            Sleep(1000);
            return g_legionReports - r0;
        };
        LONG delta = measure();
        int fix = 0;
        if (!g_legionHidOpen && !g_quitting) {
            bool wasRunning = g_legionThread != nullptr;
            if (!wasRunning) LegionListenerStart();
            delta = measure();
            if (!g_legionHidOpen) {
                Sleep(2000); // listener reopen backoff window
                delta = measure();
            }
            bool flow = g_legionHidOpen && delta > 0;
            fix = flow ? 1 : (g_legionHidOpen ? 0 : 2);
            ScFixLog("controllers-hid",
                     wasRunning ? "wait-reopen" : "start-listener",
                     flow,
                ScFmt("open=%ld reports1s=%ld total=%ld reason=%s",
                      g_legionHidOpen, delta, g_legionReports,
                      flow ? "reports-flowing" :
                      g_legionHidOpen ? "sleep-idle" :
                                        "hid-not-open"));
        }
        // Saved sleep first: if a value is saved (e.g.
        // "never") and no reports flow, apply it and
        // measure again before warning. A sleeping pad
        // cannot be woken by the command, so still-no-
        // reports stays the honest sleep-idle warn
        // ("press a button"); that press then triggers
        // the listener wake re-apply by itself.
        bool sleepTried = false, sleepOk = false;
        if (delta <= 0 && !g_quitting && g_gpSleepMinAtomic >= 0) {
            sleepTried = true;
            sleepOk = GpApplySavedSleep("selfcheck");
            delta = measure();
            bool flow2 = g_legionHidOpen && delta > 0;
            if (flow2) fix = 1;
            ScFixLog("controllers-hid", "apply-saved-sleep", flow2,
                ScFmt("sleepMin=%ld sleepOk=%d open=%ld reports1s=%ld total=%ld reason=%s",
                      g_gpSleepMinAtomic, sleepOk ? 1 : 0,
                      g_legionHidOpen, delta, g_legionReports,
                      flow2 ? "reports-flowing" :
                      g_legionHidOpen ? "sleep-idle" :
                                        "hid-not-open"));
        }
        bool flow = g_legionHidOpen && delta > 0;
        bool sleep = g_legionHidOpen && delta <= 0;
        SelfCheckRecord("controllers-hid", L"Контроллеры (HID)",
            flow ? 0 : sleep ? 1 : 2,
            ScFmt("open=%ld reports1s=%ld total=%ld reason=%s sleepMin=%ld sleepApply=%s",
                  g_legionHidOpen, delta, g_legionReports,
                  flow ? "reports-flowing" :
                  sleep ? "sleep-idle" : "hid-not-open",
                  g_gpSleepMinAtomic,
                  sleepTried ? (sleepOk ? "ok" : "failed") :
                               "not-needed"), fix);
    }
    // 7. RTSS: optional, only the smooth FPS limit needs it.
    //    No auto-fix by design; honest warn.
    {
        bool installed = !RtssInstallDir().empty();
        bool running = installed && ProcessRunning(L"RTSS.exe");
        bool shared = running && RtssSharedMemoryOk();
        SelfCheckRecord("rtss", L"RTSS (лимит FPS)",
            shared ? 0 : 1,
            ScFmt("installed=%d running=%d shared=%d (optional)",
                  installed ? 1 : 0, running ? 1 : 0, shared ? 1 : 0));
    }
    // 8. Panel: resolution/scale/position. Fix: re-dock on
    //    the UI thread and verify the rectangle afterwards.
    {
        auto panelState = [&](RECT& rc, RECT& work, UINT& dpi,
                              long& gapR) {
            rc = RECT{}; work = RECT{}; dpi = 96; gapR = -9999;
            bool have = g_hwnd && GetWindowRect(g_hwnd, &rc);
            if (have) {
                HMONITOR mon = MonitorFromWindow(g_hwnd,
                                                 MONITOR_DEFAULTTONEAREST);
                MONITORINFO mi{}; mi.cbSize = sizeof(mi);
                if (mon && GetMonitorInfoW(mon, &mi)) work = mi.rcWork;
                HMODULE u32 = GetModuleHandleW(L"user32.dll");
                typedef UINT (WINAPI* DpiFn)(HWND);
                DpiFn fn = u32 ? (DpiFn)GetProcAddress(u32,
                                                      "GetDpiForWindow")
                               : nullptr;
                if (fn) dpi = fn(g_hwnd);
                gapR = (long)(work.right - rc.right);
            }
            return have && gapR >= -2 && gapR <= 2 &&
                   rc.left >= work.left - 2;
        };
        RECT rc, work; UINT dpi; long gapR;
        bool docked = panelState(rc, work, dpi, gapR);
        int fix = 0;
        if (!docked && g_hwnd && !g_quitting) {
            PostMessageW(g_hwnd, WM_APP_SELFCHECK, 1, 0);
            Sleep(600);
            docked = panelState(rc, work, dpi, gapR);
            fix = docked ? 1 : 2;
            if (!docked) dockNeeded = 1; // one more try at the end
            ScFixLog("panel", "redock", docked,
                ScFmt("rect=%ld,%ld-%ld,%ld gapRight=%ld",
                      rc.left, rc.top, rc.right, rc.bottom, gapR));
        }
        SelfCheckRecord("panel", L"Панель", docked ? 0 : 1,
            ScFmt("rect=%ld,%ld-%ld,%ld work=%ld,%ld-%ld,%ld gapRight=%ld dpi=%u scale=%d%%",
                  rc.left, rc.top, rc.right, rc.bottom,
                  work.left, work.top, work.right, work.bottom,
                  gapR, dpi, (int)(dpi * 100 / 96)), fix);
    }
    // 9. Autostart entry + StartupApproved. Fix: reconcile
    //    (stale path / disabled flag) as at startup. An absent
    //    entry is the user's off choice: not a problem.
    {
        std::wstring entry = AutostartEntry();
        int approved = AutostartApprovedState();
        int fix = 0;
        if (!entry.empty() &&
            (approved == 0 ||
             entry != L"\"" + ExePath() + L"\"")) {
            std::wstring msg = AutostartReconcile("selfcheck");
            entry = AutostartEntry();
            approved = AutostartApprovedState();
            bool okNow = !entry.empty() && approved != 0 &&
                         entry == L"\"" + ExePath() + L"\"";
            fix = okNow ? 1 : 2;
            ScFixLog("autostart", "reconcile", okNow,
                ScFmt("entry=%d approved=%d", entry.empty() ? 0 : 1,
                      approved));
            (void)msg;
        }
        bool ok = entry.empty() || approved != 0;
        SelfCheckRecord("autostart", L"Автозапуск", ok ? 0 : 1,
            ScFmt("entry=%d approved=%d%s", entry.empty() ? 0 : 1,
                  approved, fix ? " action=reconcile" : ""), fix);
    }
    // 10. Bluetooth adapter present + radio state. Fix: only
    //     a vanished adapter is recovered (re-search, then the
    //     startup recovery); a present adapter that is off is
    //     the user's choice and is never switched on here.
    {
        bool present = BtDevicePresent();
        bool on = false;
        bool read = present && ReadBluetooth(&on);
        int fix = 0;
        if ((!present || !read) && !g_quitting) {
            Sleep(500); // re-search the radio first
            present = BtDevicePresent();
            read = present && ReadBluetooth(&on);
            if (!present && !g_btExplicitOffSession) {
                bool rec = BtStartupRecovery();
                present = BtDevicePresent();
                read = present && ReadBluetooth(&on);
                ScFixLog("bluetooth", "recover-adapter",
                         present && read,
                    ScFmt("recovery=%d adapter=%d stateRead=%d on=%d",
                          rec ? 1 : 0, present ? 1 : 0,
                          read ? 1 : 0, on ? 1 : 0));
            } else {
                ScFixLog("bluetooth", "research-radio",
                         present && read,
                    ScFmt("adapter=%d stateRead=%d on=%d explicitOff=%d",
                          present ? 1 : 0, read ? 1 : 0, on ? 1 : 0,
                          g_btExplicitOffSession ? 1 : 0));
            }
            fix = (present && read) ? 1 : 2;
        }
        SelfCheckRecord("bluetooth", L"Bluetooth",
            present ? 0 : 2,
            ScFmt("adapter=%d stateRead=%d on=%d", present ? 1 : 0,
                  read ? 1 : 0, on ? 1 : 0), fix);
    }
    // 11. Battery device + live status. Fix: reopen the
    //     battery device and re-read (verbose log on retry).
    {
        BattLive bl;
        bool ok = ReadBatteryLive(&bl, false);
        int fix = 0;
        if (!ok && !g_quitting) {
            Sleep(500);
            BattLive bl2;
            ok = ReadBatteryLive(&bl2, true);
            if (ok) bl = bl2;
            fix = ok ? 1 : 2;
            ScFixLog("battery", "reopen-device", ok,
                ScFmt("health=%d cycles=%d", bl.health, bl.cycles));
        }
        SYSTEM_POWER_STATUS ps{};
        bool psOk = GetSystemPowerStatus(&ps) != FALSE;
        SelfCheckRecord("battery", L"Батарея", ok ? 0 : 1,
            ScFmt("device=%d health=%d cycles=%d pct=%d ac=%d rateMw=%ld",
                  ok ? 1 : 0, bl.health, bl.cycles,
                  psOk ? (int)ps.BatteryLifePercent : -1,
                  psOk ? (int)ps.ACLineStatus : -1, bl.rateMw), fix);
    }
    // 12. Display mode + brightness. Fix: reconnect WMI for
    //     brightness and re-read both; the mode itself is
    //     never changed by the self-check.
    {
        int w = 0, h = 0, hz = 0;
        bool modeOk = ReadDisplayMode(&w, &h, &hz);
        int bright = ScWmiBrightness(svc);
        int fix = 0;
        if ((!modeOk || bright < 0) && !g_quitting) {
            if (bright < 0) {
                if (svc) { svc->Release(); svc = nullptr; }
                Sleep(300);
                svc = ScWmiConnect();
            }
            modeOk = ReadDisplayMode(&w, &h, &hz);
            bright = ScWmiBrightness(svc);
            bool okNow = modeOk && bright >= 0;
            fix = okNow ? 1 : 2;
            ScFixLog("display", "wmi-reconnect-reread", okNow,
                ScFmt("mode=%dx%d@%dHz modeOk=%d brightness=%d",
                      w, h, hz, modeOk ? 1 : 0, bright));
        }
        SelfCheckRecord("display", L"Экран и яркость",
            (modeOk && bright >= 0) ? 0 : 1,
            ScFmt("mode=%dx%d@%dHz modeOk=%d brightness=%d",
                  w, h, hz, modeOk ? 1 : 0, bright), fix);
    }
    if (svc) svc->Release();
    // 13. Sound: volume + microphone endpoints. Fix: endpoints
    //     are re-acquired per call, so a bounded re-read is a
    //     fresh initialisation of both.
    {
        int pct = -1; bool mute = false, micMute = false;
        bool volOk = ReadVolume(&pct, &mute);
        bool micOk = ReadMicMute(&micMute);
        int fix = 0;
        if ((!volOk || !micOk) && !g_quitting) {
            Sleep(500);
            if (!volOk) volOk = ReadVolume(&pct, &mute);
            if (!micOk) micOk = ReadMicMute(&micMute);
            bool okNow = volOk && micOk;
            fix = okNow ? 1 : 2;
            ScFixLog("sound", "reacquire-endpoints", okNow,
                ScFmt("volume=%d%% volOk=%d micOk=%d",
                      pct, volOk ? 1 : 0, micOk ? 1 : 0));
        }
        SelfCheckRecord("sound", L"Звук и микрофон",
            (volOk && micOk) ? 0 : 1,
            ScFmt("volume=%d%% mute=%d micRead=%d micMute=%d",
                  pct, mute ? 1 : 0, micOk ? 1 : 0,
                  micMute ? 1 : 0), fix);
    }
    // 14. Wi-Fi radio. Fix: re-read only; a radio that is off
    //     is the user's choice and is never switched on here.
    {
        bool on = false;
        bool ok = ReadWifi(&on);
        int fix = 0;
        if (!ok && !g_quitting) {
            Sleep(500);
            ok = ReadWifi(&on);
            fix = ok ? 1 : 2;
            ScFixLog("wifi", "reread-radio", ok,
                ScFmt("read=%d on=%d", ok ? 1 : 0, on ? 1 : 0));
        }
        SelfCheckRecord("wifi", L"Wi-Fi", ok ? 0 : 1,
            ScFmt("read=%d on=%d", ok ? 1 : 0, on ? 1 : 0), fix);
    }

    int nOk = 0, nWarn = 0, nFail = 0, nFixed = 0, nFixFailed = 0;
    AcquireSRWLockShared(&g_selfLock);
    for (auto& it : g_selfItems) {
        (it.state == 0 ? nOk : it.state == 1 ? nWarn : nFail)++;
        if (it.fix == 1) nFixed++;
        if (it.fix == 2) nFixFailed++;
    }
    ReleaseSRWLockShared(&g_selfLock);
    Log("selfcheck done ok=%d warn=%d fail=%d fixed=%d fixFailed=%d ms=%llu",
        nOk, nWarn, nFail, nFixed, nFixFailed,
        (unsigned long long)(GetTickCount64() - t0));
    InterlockedExchange(&g_selfDone, 1);
    InterlockedExchange(&g_selfRunning, 0);
    CoUninitialize();
    if (g_hwnd)
        PostMessageW(g_hwnd, WM_APP_SELFCHECK, (WPARAM)dockNeeded, 0);
    return 0;
}
static void SelfCheckStart(bool manual) {
    if (InterlockedCompareExchange(&g_selfRunning, 1, 0) != 0) {
        Log("selfcheck already running, skipped");
        return;
    }
    HANDLE th = CreateThread(nullptr, 0, SelfCheckProc,
                             manual ? (LPVOID)1 : nullptr, 0, nullptr);
    if (!th) {
        InterlockedExchange(&g_selfRunning, 0);
        Log("selfcheck CreateThread failed err=%lu", GetLastError());
        return;
    }
    CloseHandle(th);
    Log("selfcheck thread started manual=%d", manual ? 1 : 0);
}
// v2.7.4 signal (UI thread, after a finished check): footer
// status names the broken non-optional functions, and a tray
// balloon fires once per distinct problem set while the panel
// is hidden. Same problems on a manual re-run do not re-notify;
// once they clear, a later recurrence notifies again.
static void SelfCheckSignal() {
    if (!g_selfDone || g_selfRunning) return;
    std::wstring names;
    std::string key;
    int nProb = 0;
    bool hidSleep = false;
    AcquireSRWLockShared(&g_selfLock);
    for (auto& it : g_selfItems) {
        if (strcmp(it.logName, "controllers-hid") == 0 &&
            it.state == 1 &&
            it.detail.find("reason=sleep-idle") !=
                std::string::npos)
            hidSleep = true;
        if (!SelfCheckIsProblem(it)) continue;
        nProb++;
        if (!key.empty()) key += ",";
        key += it.logName;
        if (!names.empty()) names += L", ";
        names += T(it.nameRu);
    }
    ReleaseSRWLockShared(&g_selfLock);
    if (nProb == 0) {
        if (!g_selfNotifiedKey.empty()) {
            Log("selfcheck notify cleared (was %s)",
                g_selfNotifiedKey.c_str());
            g_selfNotifiedKey.clear();
        }
        // Footer status must follow the last check: a clean
        // re-check clears the old "not working" line, sleep
        // replaces it with the honest sleep note. Only a
        // status line this signal itself set is touched.
        wchar_t cur[384] = {};
        if (g_hStatus) GetWindowTextW(g_hStatus, cur, 384);
        std::wstring curS = cur;
        bool ours = curS.rfind(L"⚠ Самопроверка:", 0) == 0 ||
                    curS.rfind(L"⚠ Self-check:", 0) == 0 ||
                    curS.rfind(L"Самопроверка: контроллеры спят", 0) == 0 ||
                    curS.rfind(L"Self-check: controllers asleep", 0) == 0;
        if (hidSleep) {
            std::wstring want =
                T(L"Самопроверка: контроллеры спят/простой — нажмите кнопку на паде");
            if (curS != want) {
                SetStatus(want);
                Log("selfcheck footer status -> sleep-idle");
            }
        } else if (ours) {
            SetStatus(T(L"Самопроверка: всё работает"));
            Log("selfcheck footer status -> cleared (clean check)");
        }
        return;
    }
    wchar_t b[384];
    swprintf(b, 384,
             T(L"⚠ Самопроверка: не работает — %s. Описание ошибки в «Расширенных»"),
             names.c_str());
    SetStatus(b);
    bool balloon = false;
    if (key != g_selfNotifiedKey) {
        g_selfNotifiedKey = key;
        if (g_hwnd && !IsWindowVisible(g_hwnd)) {
            NOTIFYICONDATAW nid{}; nid.cbSize = sizeof(nid);
            nid.hWnd = g_hwnd; nid.uID = 1;
            nid.uFlags = NIF_INFO;
            nid.dwInfoFlags = NIIF_WARNING;
            wcsncpy(nid.szInfoTitle, L"LunaControl", 63);
            wcsncpy(nid.szInfo, b, 255);
            balloon = Shell_NotifyIconW(NIM_MODIFY, &nid) != FALSE;
        }
        Log("selfcheck notify problems=%d [%s] balloon=%d",
            nProb, key.c_str(), balloon ? 1 : 0);
    } else {
        Log("selfcheck notify suppressed (same problems [%s])",
            key.c_str());
    }
}
// Short summary in Advanced (UI thread): all working, or the
// unavailable/degraded names; v2.7.4 adds a per-error
// description (function, log detail, fixed or not) below it.
static void SelfCheckRefreshUi() {
    // v2.7.6: restart-as-admin only makes sense unelevated.
    if (g_hRestartAdmin)
        EnableWindow(g_hRestartAdmin, !IsUserAnAdmin());
    // v2.7.4 header signal follows the last finished check;
    // while a re-run is in flight the old signal stays honest.
    if (g_selfDone && !g_selfRunning) {
        int nProb = 0;
        AcquireSRWLockShared(&g_selfLock);
        for (auto& it : g_selfItems)
            if (SelfCheckIsProblem(it)) nProb++;
        ReleaseSRWLockShared(&g_selfLock);
        g_selfProblemCount = nProb;
    }
    if (g_hSelfWarn) {
        static int shownCount = -1;
        if (g_selfProblemCount > 0) {
            wchar_t wb[64];
            swprintf(wb, 64, T(L"⚠ Ошибка: %d"),
                     g_selfProblemCount);
            SetWindowTextW(g_hSelfWarn, wb);
            ShowWindow(g_hSelfWarn, SW_SHOW);
        } else {
            // Clear text before hiding and repaint the parent
            // header rect: invalidating the hidden child alone
            // left the red badge pixels on the composited /
            // color-key panel after a clean re-check
            // (2027-01-01, log: notify cleared, badge stayed).
            SetWindowTextW(g_hSelfWarn, L"");
            ShowWindow(g_hSelfWarn, SW_HIDE);
        }
        HWND parent = GetParent(g_hSelfWarn);
        if (parent) {
            RECT r; GetWindowRect(g_hSelfWarn, &r);
            POINT tl{r.left, r.top}, br{r.right, r.bottom};
            ScreenToClient(parent, &tl);
            ScreenToClient(parent, &br);
            RECT pr{tl.x - 2, tl.y - 2, br.x + 2, br.y + 2};
            RedrawWindow(parent, &pr, nullptr,
                         RDW_INVALIDATE | RDW_ERASE |
                         RDW_ALLCHILDREN | RDW_UPDATENOW);
        } else {
            InvalidateRect(g_hSelfWarn, nullptr, TRUE);
        }
        if (shownCount != g_selfProblemCount) {
            Log("selfcheck header badge -> %d (%s)",
                g_selfProblemCount,
                g_selfProblemCount > 0 ? "shown" : "hidden");
            shownCount = g_selfProblemCount;
        }
    }
    if (!g_hSelfCheckInfo) return;
    std::wstring s;
    if (g_selfRunning) {
        s = T(L"Самопроверка: проверяю…");
    } else if (!g_selfDone) {
        s = T(L"Самопроверка: ещё не запускалась");
    } else {
        int nOk = 0, total = 0, nFixed = 0;
        std::wstring bad, desc;
        std::vector<std::wstring> descProb, descFixed, descOther;
        bool fwFail = false; // v2.7.6 admin hint
        bool hidSleep = false; // controllers asleep/idle warn
        AcquireSRWLockShared(&g_selfLock);
        for (auto& it : g_selfItems) {
            if (strcmp(it.logName, "firmware") == 0 && it.state == 2)
                fwFail = true;
            bool sleep = strcmp(it.logName, "controllers-hid") == 0 &&
                         it.state == 1 &&
                         it.detail.find("reason=sleep-idle") !=
                             std::string::npos;
            if (sleep) hidSleep = true;
            total++;
            if (it.fix == 1) nFixed++;
            if (it.state == 0) nOk++;
            else if (!sleep) {
                if (!bad.empty()) bad += L", ";
                bad += T(it.nameRu);
            }
            // v2.7.4 description: every error/degraded item
            // with its log detail and fixed-or-not verdict.
            // Problems first-class, auto-fixed and the
            // optional RTSS warn listed honestly too.
            if (it.state != 0 || it.fix == 1) {
                std::wstring line =
                    SelfCheckIsProblem(it) ? L"⚠ " :
                    it.fix == 1 ? L"✓ " : L"· ";
                line += T(it.nameRu);
                line += L": ";
                line += OvWiden(it.detail);
                line += L" (";
                line += sleep ? T(L"контроллеры спят/простой — нажмите кнопку на паде") :
                        it.fix == 1 ? T(L"исправлено само") :
                        it.optional ? T(L"опционально") :
                                      T(L"не исправлено");
                line += L")";
                (SelfCheckIsProblem(it) ? descProb :
                 it.fix == 1 ? descFixed : descOther)
                    .push_back(line);
            }
        }
        ReleaseSRWLockShared(&g_selfLock);
        int descShown = 0, descMore = 0;
        for (auto* vec : {&descProb, &descFixed, &descOther})
            for (auto& line : *vec) {
                if (descShown >= 4) { descMore++; continue; }
                descShown++;
                if (!desc.empty()) desc += L"\n";
                desc += line;
            }
        if (descMore > 0) {
            wchar_t mb[96];
            swprintf(mb, 96, T(L"и ещё %d — детали в lunacontrol.log"),
                     descMore);
            desc += L"\n";
            desc += mb;
        }
        // v2.7.6: firmware down without admin rights has a
        // known cause and a way out; say both, in the summary.
        if (fwFail && !IsUserAnAdmin()) {
            if (!desc.empty()) desc += L"\n";
            desc += T(L"Прошивка Lenovo отдаётся только процессу с правами администратора — нажми «Перезапустить от администратора» ниже");
        }
        wchar_t b[512];
        if (hidSleep && bad.empty())
            swprintf(b, 512,
                     T(L"Самопроверка: работает %d/%d, контроллеры спят/простой — нажмите кнопку на паде. Детали — в lunacontrol.log"),
                     nOk, total);
        else if (bad.empty() && nFixed > 0)
            swprintf(b, 512,
                     T(L"Самопроверка: всё работает (%d/%d), исправлено само: %d"),
                     nOk, total, nFixed);
        else if (bad.empty())
            swprintf(b, 512, T(L"Самопроверка: всё работает (%d/%d)"),
                     nOk, total);
        else if (nFixed > 0)
            swprintf(b, 512,
                     T(L"Самопроверка: работает %d/%d, исправлено само: %d. Не удалось исправить или запасной путь: %s. Детали — в lunacontrol.log"),
                     nOk, total, nFixed, bad.c_str());
        else
            swprintf(b, 512,
                     T(L"Самопроверка: работает %d/%d. Недоступно или с запасным путём: %s. Детали — в lunacontrol.log"),
                     nOk, total, bad.c_str());
        s = b;
        if (!desc.empty()) { s += L"\n"; s += desc; }
    }
    SetWindowTextW(g_hSelfCheckInfo, s.c_str());
    InvalidateRect(g_hSelfCheckInfo, nullptr, TRUE);
    // v2.7.5: the summary/description field fits its text;
    // no fixed tall field with empty space under one line.
    ApplyAppearanceLayout();
}

// Re-read display/sound/radio state into controls (panel show, start,
// display change) so external changes are reflected. UI never lies:
// checkboxes/sliders always show the actual read state.
static void RefreshDisplaySection() {
    if (!g_hResBtn[0]) return;
    int w = 0, h = 0, hz = 0;
    if (ReadDisplayMode(&w, &h, &hz)) { g_curResW = w; g_curResH = h; g_curHz = hz; }
    RefreshDisplayButtons();
    int bright = ReadBrightness();
    if (bright >= 0 && bright <= 100) {
        SendMessageW(g_hBright, TBM_SETPOS, TRUE, bright);
        UpdateBrightLabel();
    }
    int vol = 0; bool mute = false;
    if (ReadVolume(&vol, &mute)) {
        SendMessageW(g_hVol, TBM_SETPOS, TRUE, vol);
        UpdateVolLabel();
        SendMessageW(g_hMute, BM_SETCHECK, mute ? BST_CHECKED : BST_UNCHECKED, 0);
    }
    bool wifi = false;
    if (ReadWifi(&wifi))
        SendMessageW(g_hWifi, BM_SETCHECK, wifi ? BST_CHECKED : BST_UNCHECKED, 0);
    bool bt = false;
    if (ReadBluetooth(&bt))
        SendMessageW(g_hBt, BM_SETCHECK, bt ? BST_CHECKED : BST_UNCHECKED, 0);
    WarmSyncUi(); // v2.0.1 warm filter checkbox/slider
    GfxRefreshUi("display refresh"); // v2.9.0 RSR/RIS readback
    Log("display section: %dx%d@%d bright=%d vol=%d mute=%d wifi=%d bt=%d",
        g_curResW, g_curResH, g_curHz, bright, vol, mute ? 1 : 0,
        wifi ? 1 : 0, bt ? 1 : 0);
    OvRefreshUi();
}
static void ApplyResolution(int idx) {
    Log("ApplyResolution idx=%d called", idx);
    int w = RES_LIST[idx][0], h = RES_LIST[idx][1];
    int hz = g_curHz;
    if (hz != 60 && hz != 144) hz = 60;
    if (!ModeAvailable(w, h, hz)) hz = 60;
    LONG r = ApplyDisplayMode(w, h, hz);
    int rw = 0, rh = 0, rhz = 0;
    if (ReadDisplayMode(&rw, &rh, &rhz)) { g_curResW = rw; g_curResH = rh; g_curHz = rhz; }
    RefreshDisplayButtons();
    DockPanelRight("resolution apply"); // v2.6.0
    wchar_t b[160];
    if (r == DISP_CHANGE_SUCCESSFUL)
        swprintf(b, 160, T(L"Разрешение: %d×%d @ %d Гц"), rw, rh, rhz);
    else
        swprintf(b, 160, T(L"Ошибка смены разрешения (код %ld), сейчас %d×%d @ %d Гц"), r, rw, rh, rhz);
    SetStatus(b);
}
static void ApplyRefresh(int hz) {
    Log("ApplyRefresh %d called", hz);
    LONG r = ApplyDisplayMode(g_curResW, g_curResH, hz);
    int rw = 0, rh = 0, rhz = 0;
    if (ReadDisplayMode(&rw, &rh, &rhz)) { g_curResW = rw; g_curResH = rh; g_curHz = rhz; }
    RefreshDisplayButtons();
    DockPanelRight("refresh apply"); // v2.6.0
    wchar_t b[160];
    if (r == DISP_CHANGE_SUCCESSFUL)
        swprintf(b, 160, T(L"Герцовка: %d Гц (%d×%d)"), rhz, rw, rh);
    else
        swprintf(b, 160, T(L"Ошибка смены герцовки (код %ld), сейчас %d Гц"), r, rhz);
    SetStatus(b);
}
static void LoadCurrentValues() {
    g_curMode = GetMode();
    Log("initial: mode=%ld", g_curMode);
    SyncLimitSlidersToMode(g_curMode, "startup");
    DWORD epp = 0;
    if (ReadPowerSetting(GUID_PERFEPP, &epp) && epp <= 100) {
        SendMessageW(g_hEpp, TBM_SETPOS, TRUE, (LPARAM)epp);
        Log("initial EPP=%lu", epp);
    }
    UpdateEppLabel();
    SyncThreadsUi("startup");
    DWORD boost = 0;
    if (ReadPowerSetting(GUID_BOOST, &boost)) {
        SendMessageW(g_hBoost, BM_SETCHECK, boost ? BST_CHECKED : BST_UNCHECKED, 0);
        Log("initial CPU boost=%lu", boost);
    }
    SendMessageW(g_hAutostart, BM_SETCHECK, AutostartEnabled() ? BST_CHECKED : BST_UNCHECKED, 0);
    RefreshModeButtons();
    RefreshStats();
    LoadFanCurve();
    // Fan feature probe + v0.3.4 false-success cleanup: a gate saved
    // to ini by that bug left 0x04020000=1 set. Clear gate/variant
    // keys and restore 0x04020000=0 (full-speed toggle below is
    // SetFanCooling, unrelated to the gate feature).
    {
        HRESULT h1 = 0, h2 = 0;
        long f1 = GetFeature(0x04010000, &h1);
        long f2 = GetFeature(0x04020000, &h2);
        Log("fan feature probe: 0x04010000=%ld hr=0x%08lX 0x04020000=%ld hr=0x%08lX",
            f1, (unsigned long)h1, f2, (unsigned long)h2);
        std::string gate = FanGateFromIni();
        char coolBuf[8] = {};
        {
            std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
            GetPrivateProfileStringA("fan", "cooling", "0", coolBuf,
                                    sizeof(coolBuf), ToUtf8(ini.c_str()).c_str());
        }
        bool coolingSavedOn = coolBuf[0] == '1';
        Log("fan startup: cooling saved in ini=%d feature 0x04020000=%ld",
            coolingSavedOn ? 1 : 0, f2);
        if (!gate.empty() && gate != "none" && !coolingSavedOn) {
            Log("fan startup: clearing stale gate '%s' from ini (v0.3.4 false success)",
                gate.c_str());
            FanIniClear("gate");
            FanIniClear("variant");
            if (f2 == 1) {
                HRESULT rhr = SetFeature(0x04020000, 0, "fan-gate-startup-restore");
                Log("fan startup: restored 0x04020000=0 hr=0x%08lX readback=%ld",
                    (unsigned long)rhr, GetFeature(0x04020000));
            }
        }
    }
    // Fan cooling probe (read-only): diag showed GetFanCount/speeds/
    // max = 0, GetFanCoolingStatus = 0 on this device.
    {
        struct { const wchar_t* name; } probes[] = {
            {L"IsSupportFanCooling"}, {L"GetFanCount"},
            {L"GetFanMaxSpeed"}, {L"GetFan1Speed"}, {L"GetFan2Speed"},
        };
        for (auto& pr : probes) {
            long v = -1;
            HRESULT hr = CallInt(g_gamezonePath, L"LENOVO_GAMEZONE_DATA",
                                 pr.name, nullptr, 0, nullptr, 0, L"Data", &v);
            Log("fan cooling probe %ls hr=0x%08lX Data=%ld",
                pr.name, (unsigned long)hr, v);
        }
        HRESULT shr = 0;
        long st = FanCoolingStatus(&shr);
        Log("fan cooling status at startup=%ld hr=0x%08lX", st, (unsigned long)shr);
        if (g_hFanCooling) {
            long feat = GetFeature(0x04020000);
            bool on = (SUCCEEDED(shr) && st) || feat == 1;
            Log("fan cooling checkbox init: status=%ld feature=%ld -> %d",
                st, feat, on ? 1 : 0);
            SendMessageW(g_hFanCooling, BM_SETCHECK,
                         on ? BST_CHECKED : BST_UNCHECKED, 0);
        }
    }
    WarmInit(); // v2.0.1: capture orig ramp, restore saved filter
    RefreshDisplaySection();
    RefreshFpsSection();
    GpLoadIni();
    // Saved controller sleep does not survive in firmware
    // across restarts/idle: write it back once at startup.
    // If the pads are asleep this may fail or land without
    // waking them; wake/reconnect + periodic paths retry.
    GpApplySavedSleep("startup");
    StickCursorLoadIni(); // v2.6.3
    OvLoadConfig(); OvApplyState("import settings"); // v2.6.5 style
    MacroLoadIni();
    MacroSyncUi();
    MacroHookUpdate();
    RefreshGamepadSection();
    RefreshSystemSection();
}

// Apply custom limits. CRITICAL: all three limits are always written
// together after switching to Custom - a lone SPL write gets reverted
// by the firmware/Legion Space within seconds (proven on device).
static void ApplyLimits() {
    Log("ApplyLimits called");
    int spl = SliderVal(g_hSpl), sppt = SliderVal(g_hSppt), fppt = SliderVal(g_hFppt);
    if (spl < 5) spl = 5; if (spl > 30) spl = 30;
    if (sppt < spl) sppt = spl;          // enforce SPL <= SPPT <= FPPT
    if (sppt > 35) sppt = 35;
    if (fppt < sppt) fppt = sppt;
    if (fppt > 41) fppt = 41;
    SendMessageW(g_hSpl, TBM_SETPOS, TRUE, spl);
    SendMessageW(g_hSppt, TBM_SETPOS, TRUE, sppt);
    SendMessageW(g_hFppt, TBM_SETPOS, TRUE, fppt);
    UpdateLimitLabels();
    SetStatus(T(L"Применяю лимиты…"));
    UpdateWindow(g_hwnd);
    // Proven on device (v0.1 log): when the mode actually changes to
    // Custom, Legion Space/DAService asynchronously re-applies its
    // stored custom profile ~1 s later and overwrites limits written
    // too soon after the switch. So: wait 2 s after a real mode
    // change, write all three, verify after 800 ms, and re-apply
    // up to two more times if the readback was overwritten.
    long modeBefore = GetMode();
    HRESULT hrMode = SetMode(MODE_CUSTOM);
    if (modeBefore != MODE_CUSTOM) Sleep(2000);
    HRESULT h1 = 0, h2 = 0, h3 = 0;
    long rSpl = -1, rSppt = -1, rFppt = -1;
    for (int attempt = 1; attempt <= 3; attempt++) {
        h1 = SetFeature(ID_SPL_CUSTOM, spl, "SPL custom");
        Sleep(300);
        h2 = SetFeature(ID_SPPT_CUSTOM, sppt, "SPPT custom");
        Sleep(300);
        h3 = SetFeature(ID_FPPT_CUSTOM, fppt, "FPPT custom");
        Sleep(800);
        rSpl = GetFeature(ID_SPL_CUSTOM);
        rSppt = GetFeature(ID_SPPT_CUSTOM);
        rFppt = GetFeature(ID_FPPT_CUSTOM);
        Log("apply attempt %d: readback %ld/%ld/%ld (want %d/%d/%d)",
            attempt, rSpl, rSppt, rFppt, spl, sppt, fppt);
        if (rSpl == spl && rSppt == sppt && rFppt == fppt) break;
        if (attempt < 3) Sleep(1500);
    }
    g_curMode = GetMode();
    RefreshModeButtons();
    Log("apply limits %d/%d/%d -> readback %ld/%ld/%ld mode=%ld hrs mode=0x%08lX %08lX %08lX %08lX",
        spl, sppt, fppt, rSpl, rSppt, rFppt, g_curMode,
        (unsigned long)hrMode, (unsigned long)h1, (unsigned long)h2, (unsigned long)h3);
    wchar_t buf[256];
    if (SUCCEEDED(hrMode) && SUCCEEDED(h1) && SUCCEEDED(h2) && SUCCEEDED(h3) &&
        rSpl == spl && rSppt == sppt && rFppt == fppt) {
        swprintf(buf, 256, T(L"Custom: SPL %d / SPPT %d / FPPT %d Вт — применено"), spl, sppt, fppt);
    } else {
        swprintf(buf, 256, T(L"Ошибка записи (hr %08lX/%08lX/%08lX), в прошивке %ld/%ld/%ld"),
                 (unsigned long)h1, (unsigned long)h2, (unsigned long)h3, rSpl, rSppt, rFppt);
    }
    SetStatus(buf);
}
static void ApplyMode(long mode) {
    Log("ApplyMode %ld called", mode);
    SetStatus(T(L"Переключаю режим…"));
    UpdateWindow(g_hwnd);
    HRESULT hr = SetMode(mode);
    Sleep(300);
    g_curMode = GetMode();
    RefreshModeButtons();
    SyncLimitSlidersToMode(g_curMode, "mode switch");
    wchar_t buf[160];
    if (SUCCEEDED(hr) && g_curMode == mode)
        swprintf(buf, 160, T(L"Режим: %s"), ModeName(mode));
    else
        swprintf(buf, 160, T(L"Ошибка режима (hr %08lX), текущий: %s"),
                 (unsigned long)hr, ModeName(g_curMode));
    SetStatus(buf);
    Log("apply mode %ld -> current %ld hr=0x%08lX", mode, g_curMode, (unsigned long)hr);
}
static void ApplyEpp() {
    Log("ApplyEpp called");
    int epp = SliderVal(g_hEpp);
    bool ok = WritePowerSetting(GUID_PERFEPP, (DWORD)epp, "PERFEPP");
    DWORD back = 0xFFFFFFFF;
    bool readOk = ReadPowerSetting(GUID_PERFEPP, &back);
    wchar_t buf[160];
    if (ok && readOk && (int)back == epp)
        swprintf(buf, 160, T(L"EPP = %d применён (0 = CPU, 100 = GPU)"), epp);
    else
        swprintf(buf, 160, T(L"Ошибка EPP, текущее значение: %lu"), back);
    SetStatus(buf);
    Log("apply EPP %d ok=%d readback=%lu", epp, ok ? 1 : 0, back);
}
static void ApplyThreads() {
    int logical = LogicalProcessors();
    int threads = SliderVal(g_hThreads);
    bool ok = WriteCpuThreads(threads);
    wchar_t buf[200];
    if (ok && threads >= logical)
        swprintf(buf, 200, T(L"Потоки CPU: без лимита (%d), парковка снята"), logical);
    else if (ok)
        swprintf(buf, 200, T(L"Потоки CPU: лимит %d из %d (%d%%) применён и проверен чтением"),
                 ReadCpuThreads(), logical, ReadCpuThreadsPct());
    else {
        DWORD pct = 0; ReadPowerSetting(GUID_CPMAX, &pct);
        swprintf(buf, 200, T(L"Ошибка потоков CPU, текущее значение: %d%%"), (int)pct);
    }
    SetStatus(buf);
    Log("apply cpu threads %d/%d ok=%d", threads, logical, ok?1:0);
    SyncThreadsUi("after apply");
}

// ---------- profiles (v0.6) ----------
// Four slots in lunacontrol-profiles.ini beside the exe, sections
// [profile1]..[profile4]. A profile captures mode + custom limits,
// EPP, fan curve, full-speed, FPS limit, resolution/refresh,
// brightness, volume/mute and gamepad settings. -1 = value could
// not be read at capture time; such steps are skipped on apply.
// Apply reuses the proven per-section apply paths (race-safe
// ApplyLimits for Custom, ApplyFanCurve gotweaks64-first, RTSS
// profile write, HID writes), logs every step, continues on
// partial failure and reports honestly. Auto-profile per game
// added in v1.9.3 (below); rename + full UI refresh in v1.9.4.
struct Profile {
    bool filled = false;
    std::wstring name; // v1.9.4 custom slot name, empty = default
    long mode = -1;
    int spl = -1, sppt = -1, fppt = -1;
    int epp = -1;
    int fan[10] = {-1,-1,-1,-1,-1,-1,-1,-1,-1,-1};
    int fullSpeed = -1;   // 0/1
    int fps = -1;         // 0 = off
    int resW = -1, resH = -1, hz = -1;
    int bright = -1, vol = -1, mute = -1;
    int gpVib = -1, gpLight = -1, gpBright = -1; // old gpvibmode key ignored
    int gpR = -1, gpG = -1, gpB = -1, gpLMode = -1, gpSpeed = -1;
    int gpTouch = -1, gpTpVib = -1;
    // v1.6 extras (saved-settings snapshot; also stored in
    // profile slots, -1 in old files = skip on apply)
    int remap[5] = {-1,-1,-1,-1,-1};
    int dzL = -1, dzR = -1;
    int legion[2] = {-1, -1};
    int legionLong[2] = {-1, -1}; // v1.9.1
    int chargeLimit = -1, wifi = -1, bt = -1, boost = -1, micMute = -1;
    int cpuThreads = -1; // v2.0.0, logical count = no limit
    int warmEnabled = -1, warmIntensity = -1; // v2.0.1 warm filter
    // v2.6.3 stick cursor (-1 in old files = skip on apply)
    int scEnabled = -1, scStick = -1, scSensX = -1, scSensY = -1;
    int scDz = -1, scActBtn = -1, scActMode = -1, scActDelay = -1;
    int scClicks = -1; // v2.6.4 LT/RT clicks
    int ovStyle = -1; // v2.6.5 overlay style classic/Steam Deck
};
static const int PROFILE_COUNT = 8; // v2.8.0 point 7: was 4
static Profile g_profiles[PROFILE_COUNT];
// v1.9.4: display name of a slot (custom name or «Профиль N»).
static std::wstring ProfileDisplayName(int idx) {
    if (idx >= 0 && idx < PROFILE_COUNT && !g_profiles[idx].name.empty())
        return g_profiles[idx].name;
    wchar_t b[64];
    swprintf(b, 64, T(L"Профиль %d"), idx + 1);
    return b;
}
static Profile g_startupSnapshot;
static bool g_snapshotTaken = false;

static std::wstring ProfilesIniPath() {
    return ExeDir() + L"\\lunacontrol-profiles.ini";
}
static int ProfIniGet(const char* sec, const char* key, int def) {
    char buf[32] = {};
    GetPrivateProfileStringA(sec, key, "", buf, sizeof(buf),
                             ToUtf8(ProfilesIniPath().c_str()).c_str());
    return buf[0] ? atoi(buf) : def;
}
static void ProfIniSet(const char* sec, const char* key, int v) {
    char buf[32]; snprintf(buf, sizeof(buf), "%d", v);
    WritePrivateProfileStringA(sec, key, buf,
                               ToUtf8(ProfilesIniPath().c_str()).c_str());
}
static int ClampI(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

static Profile CaptureCurrentProfile(const char* what) {
    Profile pr;
    pr.filled = true;
    pr.mode = GetMode();
    long spl = GetFeature(ID_SPL_CUSTOM);
    long sppt = GetFeature(ID_SPPT_CUSTOM);
    long fppt = GetFeature(ID_FPPT_CUSTOM);
    if (spl >= 5 && spl <= 30) pr.spl = (int)spl;
    if (sppt >= 5 && sppt <= 35) pr.sppt = (int)sppt;
    if (fppt >= 5 && fppt <= 41) pr.fppt = (int)fppt;
    DWORD epp = 0;
    if (ReadPowerSetting(GUID_PERFEPP, &epp) && epp <= 100) pr.epp = (int)epp;
    {
        std::vector<long> fan, sensor;
        if (ReadFanTable(fan, sensor, true) && fan.size() >= 10) {
            for (int i = 0; i < 10; i++) pr.fan[i] = ClampI((int)fan[i], 0, 100);
        } else if (g_hFanSlider[0]) {
            for (int i = 0; i < 10; i++) pr.fan[i] = ClampI(SliderVal(g_hFanSlider[i]), 0, 100);
        }
    }
    {
        long feat = GetFeature(0x04020000);
        long st = FanCoolingStatus();
        pr.fullSpeed = (feat == 1 || st == 1) ? 1 : 0;
    }
    pr.fps = RtssReadFpsLimit();
    {
        int w = 0, h = 0, hz = 0;
        if (ReadDisplayMode(&w, &h, &hz)) { pr.resW = w; pr.resH = h; pr.hz = hz; }
    }
    pr.bright = ReadBrightness();
    {
        int vol = -1; bool mute = false;
        if (ReadVolume(&vol, &mute)) { pr.vol = vol; pr.mute = mute ? 1 : 0; }
    }
    pr.gpVib = g_gp.vib;
    pr.gpLight = g_gp.light ? 1 : 0; pr.gpBright = g_gp.bright;
    pr.gpR = g_gp.r; pr.gpG = g_gp.g; pr.gpB = g_gp.b;
    pr.gpLMode = g_gp.lmode; pr.gpSpeed = g_gp.speed;
    pr.gpTouch = g_gp.touch ? 1 : 0; pr.gpTpVib = g_gp.tpVib;
    for (int i = 0; i < 5; i++) pr.remap[i] = g_gp.remap[i];
    pr.dzL = g_gp.dzL; pr.dzR = g_gp.dzR;
    pr.legion[0] = g_gp.legion[0]; pr.legion[1] = g_gp.legion[1];
    pr.legionLong[0] = g_gp.legionLong[0]; pr.legionLong[1] = g_gp.legionLong[1];
    { long cl = ReadChargeLimit(); if (cl == 0 || cl == 1) pr.chargeLimit = (int)cl; }
    { bool on = false; if (ReadWifi(&on)) pr.wifi = on ? 1 : 0; }
    { bool on = false; if (ReadBluetooth(&on)) pr.bt = on ? 1 : 0; }
    { DWORD b = 0xFFFFFFFF;
      if (ReadPowerSetting(GUID_BOOST, &b) && b <= 1) pr.boost = (int)b; }
    pr.cpuThreads = ReadCpuThreads();
    pr.warmEnabled = g_warmEnabled ? 1 : 0;
    pr.warmIntensity = g_warmIntensity;
    pr.scEnabled = (int)g_sc.enabled; pr.scStick = (int)g_sc.stick;
    pr.scSensX = (int)g_sc.sensX; pr.scSensY = (int)g_sc.sensY;
    pr.scDz = (int)g_sc.deadzone; pr.scActBtn = (int)g_sc.actBtn;
    pr.scActMode = (int)g_sc.actMode; pr.scActDelay = (int)g_sc.actDelay;
    pr.scClicks = (int)g_sc.clicks; // v2.6.4
    pr.ovStyle = OvCfgCopy().style; // v2.6.5
    { bool m = false; if (ReadMicMute(&m)) pr.micMute = m ? 1 : 0; }
    Log("profile capture (%s): mode=%ld limits=%d/%d/%d epp=%d fan=%d %d %d %d %d %d %d %d %d %d "
        "fullspeed=%d fps=%d res=%dx%d@%d bright=%d vol=%d mute=%d gp vib=%d light=%d "
        "bright=%d rgb=%d,%d,%d lmode=%d touch=%d tpvib=%d",
        what, pr.mode, pr.spl, pr.sppt, pr.fppt, pr.epp,
        pr.fan[0], pr.fan[1], pr.fan[2], pr.fan[3], pr.fan[4],
        pr.fan[5], pr.fan[6], pr.fan[7], pr.fan[8], pr.fan[9],
        pr.fullSpeed, pr.fps, pr.resW, pr.resH, pr.hz, pr.bright,
        pr.vol, pr.mute, pr.gpVib, pr.gpLight, pr.gpBright,
        pr.gpR, pr.gpG, pr.gpB, pr.gpLMode, pr.gpTouch, pr.gpTpVib);
    return pr;
}
// v1.6: profile read/write shared by slots and the saved-
// settings snapshot (lunacontrol-saved.ini [saved]).
static std::wstring SavedIniPath() {
    return ExeDir() + L"\\lunacontrol-saved.ini";
}
static void ProfIniSetP(const std::wstring& path, const char* sec,
                        const char* key, int v) {
    char buf[32]; snprintf(buf, sizeof(buf), "%d", v);
    WritePrivateProfileStringA(sec, key, buf, ToUtf8(path.c_str()).c_str());
}
static int ProfIniGetP(const std::wstring& path, const char* sec,
                       const char* key, int def) {
    char buf[32] = {};
    GetPrivateProfileStringA(sec, key, "", buf, sizeof(buf),
                             ToUtf8(path.c_str()).c_str());
    return buf[0] ? atoi(buf) : def;
}
static void WriteProfileIni(const std::wstring& path, const char* sec,
                            const Profile& pr) {
    auto set = [&](const char* k, int v) { ProfIniSetP(path, sec, k, v); };
    set("filled", 1);
    set("mode", (int)pr.mode);
    set("spl", pr.spl); set("sppt", pr.sppt);
    set("fppt", pr.fppt); set("epp", pr.epp);
    for (int i = 0; i < 10; i++) {
        char key[8]; snprintf(key, sizeof(key), "fan%d", i);
        set(key, pr.fan[i]);
    }
    set("fullspeed", pr.fullSpeed);
    set("fps", pr.fps);
    set("resw", pr.resW); set("resh", pr.resH); set("hz", pr.hz);
    set("bright", pr.bright); set("vol", pr.vol); set("mute", pr.mute);
    set("gpvib", pr.gpVib); // gpvibmode no longer written
    set("gplight", pr.gpLight); set("gpbright", pr.gpBright);
    set("gpr", pr.gpR); set("gpg", pr.gpG); set("gpb", pr.gpB);
    set("gplmode", pr.gpLMode); set("gpspeed", pr.gpSpeed);
    set("gptouch", pr.gpTouch); set("gptpvib", pr.gpTpVib);
    static const char* rk[5] = {"remap_y1","remap_y2","remap_y3",
                                "remap_m2","remap_m3"};
    for (int i = 0; i < 5; i++) set(rk[i], pr.remap[i]);
    set("dzl", pr.dzL); set("dzr", pr.dzR);
    set("legion_l", pr.legion[0]); set("legion_r", pr.legion[1]);
    set("legion_l_long", pr.legionLong[0]); set("legion_r_long", pr.legionLong[1]);
    set("chargelimit", pr.chargeLimit);
    set("wifi", pr.wifi); set("bt", pr.bt);
    set("boost", pr.boost); set("micmute", pr.micMute);
    set("cputhreads", pr.cpuThreads);
    set("warmenabled", pr.warmEnabled); set("warmfilter", pr.warmIntensity);
    set("scenabled", pr.scEnabled); set("scstick", pr.scStick);
    set("scsensx", pr.scSensX); set("scsensy", pr.scSensY);
    set("scdz", pr.scDz); set("scactbtn", pr.scActBtn);
    set("scactmode", pr.scActMode); set("scactdelay", pr.scActDelay);
    set("scclicks", pr.scClicks); // v2.6.4
    set("ovstyle", pr.ovStyle); // v2.6.5
    // v1.9.4: custom name (UTF-16 value; empty removes the key).
    std::wstring wsec(sec, sec + strlen(sec));
    WritePrivateProfileStringW(wsec.c_str(), L"name",
                               pr.name.empty() ? nullptr : pr.name.c_str(),
                               path.c_str());
}
static Profile ReadProfileIni(const std::wstring& path, const char* sec) {
    Profile pr;
    auto get = [&](const char* k) { return ProfIniGetP(path, sec, k, -1); };
    // v1.9.4: name survives even on an empty (never saved) slot.
    {
        std::wstring wsec(sec, sec + strlen(sec));
        wchar_t nb[64] = {};
        GetPrivateProfileStringW(wsec.c_str(), L"name", L"", nb,
                                 64, path.c_str());
        pr.name = nb;
        if (pr.name.size() > 24) pr.name.resize(24);
    }
    pr.filled = ProfIniGetP(path, sec, "filled", 0) != 0;
    if (!pr.filled) return pr;
    pr.mode = get("mode");
    pr.spl = get("spl"); pr.sppt = get("sppt");
    pr.fppt = get("fppt"); pr.epp = get("epp");
    for (int i = 0; i < 10; i++) {
        char key[8]; snprintf(key, sizeof(key), "fan%d", i);
        pr.fan[i] = get(key);
    }
    pr.fullSpeed = get("fullspeed");
    pr.fps = get("fps");
    pr.resW = get("resw"); pr.resH = get("resh"); pr.hz = get("hz");
    pr.bright = get("bright"); pr.vol = get("vol"); pr.mute = get("mute");
    pr.gpVib = get("gpvib"); // old gpvibmode key read-ignored
    pr.gpLight = get("gplight"); pr.gpBright = get("gpbright");
    pr.gpR = get("gpr"); pr.gpG = get("gpg"); pr.gpB = get("gpb");
    pr.gpLMode = get("gplmode"); pr.gpSpeed = get("gpspeed");
    pr.gpTouch = get("gptouch"); pr.gpTpVib = get("gptpvib");
    static const char* rk[5] = {"remap_y1","remap_y2","remap_y3",
                                "remap_m2","remap_m3"};
    for (int i = 0; i < 5; i++) pr.remap[i] = get(rk[i]);
    pr.dzL = get("dzl"); pr.dzR = get("dzr");
    pr.legion[0] = get("legion_l"); pr.legion[1] = get("legion_r");
    pr.legionLong[0] = get("legion_l_long"); pr.legionLong[1] = get("legion_r_long");
    pr.chargeLimit = get("chargelimit");
    pr.wifi = get("wifi"); pr.bt = get("bt");
    pr.boost = get("boost"); pr.micMute = get("micmute");
    pr.cpuThreads = get("cputhreads");
    pr.warmEnabled = get("warmenabled"); pr.warmIntensity = get("warmfilter");
    pr.scEnabled = get("scenabled"); pr.scStick = get("scstick");
    pr.scSensX = get("scsensx"); pr.scSensY = get("scsensy");
    pr.scDz = get("scdz"); pr.scActBtn = get("scactbtn");
    pr.scActMode = get("scactmode"); pr.scActDelay = get("scactdelay");
    pr.scClicks = get("scclicks"); // v2.6.4, -1 in old files
    pr.ovStyle = get("ovstyle"); // v2.6.5, -1 in old files
    return pr;
}
static void SaveProfileSlot(int idx) {
    Profile pr = CaptureCurrentProfile("save slot");
    pr.name = g_profiles[idx].name; // v1.9.4: keep custom name
    g_profiles[idx] = pr;
    char sec[16]; snprintf(sec, sizeof(sec), "profile%d", idx + 1);
    WriteProfileIni(ProfilesIniPath(), sec, pr);
    Log("profile %d saved to %s", idx + 1,
        ToUtf8(ProfilesIniPath().c_str()).c_str());
}
static void RefreshProfilesSection();
static void RefreshAutoProfileUi(); // v1.9.3
static void AppearanceSyncLabels(); // defined with appearance below
static void DeleteProfileSlot(int idx) {
    char sec[16]; snprintf(sec, sizeof(sec), "profile%d", idx + 1);
    // NULL key + NULL value removes the whole section.
    BOOL ok = WritePrivateProfileStringA(
        sec, nullptr, nullptr, ToUtf8(ProfilesIniPath().c_str()).c_str());
    DWORD err = ok ? 0 : GetLastError();
    Log("profile %d deleted ok=%d err=%lu", idx + 1, ok ? 1 : 0, err);
    std::wstring dispName = ProfileDisplayName(idx);
    if (ok) g_profiles[idx] = Profile();
    RefreshProfilesSection();
    wchar_t b[128];
    if (ok) swprintf(b, 128, T(L"%s удалён"), dispName.c_str());
    else swprintf(b, 128, T(L"Не удалось удалить %s — см. лог"), dispName.c_str());
    SetStatus(b);
}
static void LoadProfiles() {
    for (int idx = 0; idx < PROFILE_COUNT; idx++) {
        char sec[16]; snprintf(sec, sizeof(sec), "profile%d", idx + 1);
        Profile pr = ReadProfileIni(ProfilesIniPath(), sec);
        g_profiles[idx] = pr;
        Log("profile %d loaded filled=%d name=%s mode=%ld limits=%d/%d/%d fps=%d",
            idx + 1, pr.filled ? 1 : 0, ToUtf8(pr.name.c_str()).c_str(),
            pr.mode, pr.spl, pr.sppt, pr.fppt, pr.fps);
    }
    // v2.8.0: shown slots from ini; first run shows only up
    // to the last filled/named slot (min 1), not all 8 rows.
    std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
    int saved = (int)GetPrivateProfileIntW(L"profiles", L"visible_count", 0, ini.c_str());
    if (saved >= 1 && saved <= PROFILE_COUNT) g_profileVisible = saved;
    else {
        g_profileVisible = 1;
        for (int i = 0; i < PROFILE_COUNT; i++)
            if (g_profiles[i].filled || !g_profiles[i].name.empty())
                g_profileVisible = i + 1;
    }
    Log("profiles visible loaded=%d saved=%d", g_profileVisible, saved);
}
static void ProfilesSaveVisible() {
    IniSetInt("profiles", "visible_count", g_profileVisible);
    if (g_hProfAdd) EnableWindow(g_hProfAdd, g_profileVisible < PROFILE_COUNT);
    if (g_hProfRemove) EnableWindow(g_hProfRemove, g_profileVisible > 1);
    Log("profiles visible=%d max=%d", g_profileVisible, PROFILE_COUNT);
}
static void ProfileAddClicked() {
    if (g_profileVisible >= PROFILE_COUNT) {
        SetStatus(T(L"Профилей уже максимум — 8")); return;
    }
    g_profileVisible++;
    ProfilesSaveVisible();
    RefreshProfilesSection();
    ApplyAppearanceLayout();
    wchar_t b[128];
    swprintf(b, 128, T(L"Профиль добавлен: показано %d из 8"), g_profileVisible);
    SetStatus(b);
}
static void ProfileRemoveClicked() {
    if (g_profileVisible <= 1) return;
    int idx = g_profileVisible - 1;
    if (g_profiles[idx].filled || !g_profiles[idx].name.empty()) {
        SetStatus(T(L"Последний профиль не пустой — сначала удали его кнопкой «Удалить»"));
        Log("profiles remove refused idx=%d filled=%d named=%d", idx + 1,
            g_profiles[idx].filled ? 1 : 0, g_profiles[idx].name.empty() ? 0 : 1);
        return;
    }
    g_profileVisible--;
    if (g_autoSel >= g_profileVisible) g_autoSel = g_profileVisible - 1;
    ProfilesSaveVisible();
    ApplyAppearanceLayout();
    wchar_t b[128];
    swprintf(b, 128, T(L"Профиль убран: показано %d из 8"), g_profileVisible);
    SetStatus(b);
}
static void RefreshProfilesSection() {
    for (int i = 0; i < PROFILE_COUNT; i++) {
        if (!g_hProfInfo[i]) continue;
        const Profile& pr = g_profiles[i];
        wchar_t b[256];
        std::wstring dispName = ProfileDisplayName(i);
        if (!pr.filled) {
            swprintf(b, 256, T(L"%s: пустой"), dispName.c_str());
        } else {
            wchar_t fps[32];
            if (pr.fps < 0) swprintf(fps, 32, L"FPS --");
            else if (pr.fps == 0) swprintf(fps, 32, T(L"FPS выкл"));
            else swprintf(fps, 32, L"FPS %d", pr.fps);
            swprintf(b, 256, T(L"%s: %s %d/%d/%d Вт · %s · %d×%d@%d"),
                     dispName.c_str(), ModeName(pr.mode), pr.spl, pr.sppt,
                     pr.fppt, fps, pr.resW, pr.resH, pr.hz);
        }
        SetWindowTextW(g_hProfInfo[i], b);
    }
}
// v1.9.4: key-values suffix for apply statuses, read from the
// actual panel state after refresh: «Custom 18/20/22 Вт · FPS 50».
static std::wstring AppliedKeyValues() {
    wchar_t fps[32];
    if (g_fpsLimit < 0) swprintf(fps, 32, L"FPS --");
    else if (g_fpsLimit == 0) swprintf(fps, 32, T(L"FPS выкл"));
    else swprintf(fps, 32, L"FPS %d", g_fpsLimit);
    wchar_t b[128];
    swprintf(b, 128, T(L"%s %d/%d/%d Вт · %s"), ModeName(g_curMode),
             SliderVal(g_hSpl), SliderVal(g_hSppt), SliderVal(g_hFppt), fps);
    return b;
}
// v1.9.4: re-read EVERYTHING from actual state into the panel.
// User report: auto-profile applied (overlay showed TDP change)
// but the open panel looked unchanged, so it was unclear whether
// settings had switched. Called at the end of every profile
// apply (auto, manual, saved-settings restore, pre-game
// restore) so sliders/buttons/checkboxes always show reality.
static void RefreshAllPanelUi(const char* why) {
    Log("ui refresh after profile apply (%s)", why);
    g_curMode = GetMode();
    RefreshModeButtons();
    SyncLimitSlidersToMode(g_curMode, "ui refresh");
    DWORD epp = 0;
    if (ReadPowerSetting(GUID_PERFEPP, &epp) && epp <= 100 && g_hEpp)
        SendMessageW(g_hEpp, TBM_SETPOS, TRUE, (LPARAM)epp);
    if (g_hEpp) UpdateEppLabel();
    SyncThreadsUi("ui refresh");
    DWORD boost = 0;
    if (ReadPowerSetting(GUID_BOOST, &boost) && g_hBoost)
        SendMessageW(g_hBoost, BM_SETCHECK,
                     boost ? BST_CHECKED : BST_UNCHECKED, 0);
    if (g_hAutostart)
        SendMessageW(g_hAutostart, BM_SETCHECK,
                     AutostartEnabled() ? BST_CHECKED : BST_UNCHECKED, 0);
    LoadFanCurve(false); // curve sliders from firmware, keep baseline
    if (g_hFanCooling) {
        bool on = GetFeature(0x04020000) == 1 || FanCoolingStatus() == 1;
        SendMessageW(g_hFanCooling, BM_SETCHECK,
                     on ? BST_CHECKED : BST_UNCHECKED, 0);
    }
    RefreshFpsSection();
    RefreshDisplaySection(); // res/hz/bright/vol/mute/wifi/bt + overlay UI
    RefreshSystemSection();  // battery/charge limit/mic
    GpPresencePoll("ui refresh");
    GpSyncUi();              // vib/light/touch/deadzones/remap/legion
    RemapSyncLabels();
    LegionSyncLabels();
    MacroSyncUi();
    OvRefreshUi();
    RefreshProfilesSection();
    RefreshAutoProfileUi();
    TilesRefresh(); // v2.4.8
    AppearanceSyncLabels();
    for (auto h : g_hLangBtn) if (h) InvalidateRect(h, nullptr, TRUE);
    RefreshStats(); // header temps/fan/battery/mode
    if (g_hCanvas)
        RedrawWindow(g_hCanvas, nullptr, nullptr,
                     RDW_INVALIDATE | RDW_ALLCHILDREN);
    if (g_hwnd)
        RedrawWindow(g_hwnd, nullptr, nullptr,
                     RDW_INVALIDATE | RDW_ALLCHILDREN);
}
// Apply one captured profile. Every step logged; a failed step does
// not stop the rest. Returns via status: full or partial apply.
static void ApplyProfileData(const Profile& pr, const wchar_t* label) {
    Log("profile apply (%s) start", ToUtf8(label).c_str());
    int okSteps = 0, failSteps = 0;
    auto step = [&](const char* name, bool ok) {
        Log("profile step %s ok=%d", name, ok ? 1 : 0);
        if (ok) okSteps++; else failSteps++;
    };
    wchar_t sb[160];
    swprintf(sb, 160, T(L"Применяю %s…"), label);
    SetStatus(sb); UpdateWindow(g_hwnd);

    // 1. Mode + limits. Custom goes through the race-safe
    // ApplyLimits; for other modes the dormant custom limits are
    // written all-three-together first, then the mode is switched.
    if (pr.mode > 0 && pr.spl > 0 && pr.sppt > 0 && pr.fppt > 0) {
        SendMessageW(g_hSpl, TBM_SETPOS, TRUE, pr.spl);
        SendMessageW(g_hSppt, TBM_SETPOS, TRUE, pr.sppt);
        SendMessageW(g_hFppt, TBM_SETPOS, TRUE, pr.fppt);
        UpdateLimitLabels();
        if (pr.mode == MODE_CUSTOM) {
            ApplyLimits();
        } else {
            HRESULT h1 = SetFeature(ID_SPL_CUSTOM, pr.spl, "profile SPL");
            Sleep(300);
            HRESULT h2 = SetFeature(ID_SPPT_CUSTOM, pr.sppt, "profile SPPT");
            Sleep(300);
            HRESULT h3 = SetFeature(ID_FPPT_CUSTOM, pr.fppt, "profile FPPT");
            Log("profile dormant limits write hrs %08lX %08lX %08lX",
                (unsigned long)h1, (unsigned long)h2, (unsigned long)h3);
            ApplyMode(pr.mode);
        }
        long m = GetMode();
        long rSpl = GetFeature(ID_SPL_CUSTOM);
        long rSppt = GetFeature(ID_SPPT_CUSTOM);
        long rFppt = GetFeature(ID_FPPT_CUSTOM);
        Log("profile mode/limits readback mode=%ld limits=%ld/%ld/%ld",
            m, rSpl, rSppt, rFppt);
        step("mode+limits", m == pr.mode && rSpl == pr.spl &&
             rSppt == pr.sppt && rFppt == pr.fppt);
    } else if (pr.mode > 0) {
        ApplyMode(pr.mode);
        step("mode", GetMode() == pr.mode);
    }
    // 2. EPP.
    if (pr.epp >= 0) {
        SendMessageW(g_hEpp, TBM_SETPOS, TRUE, ClampI(pr.epp, 0, 100));
        UpdateEppLabel();
        ApplyEpp();
        DWORD back = 0xFFFFFFFF;
        bool readOk = ReadPowerSetting(GUID_PERFEPP, &back);
        step("epp", readOk && (int)back == pr.epp);
    }
    // 2b. CPU thread limit (v2.0.0).
    if (pr.cpuThreads >= 2) {
        int logical = LogicalProcessors();
        int want = pr.cpuThreads > logical ? logical : pr.cpuThreads;
        if (g_hThreads) SendMessageW(g_hThreads, TBM_SETPOS, TRUE, want);
        UpdateThreadsLabel();
        step("cpu-threads", WriteCpuThreads(want) && ReadCpuThreads() == want);
    }
    // 3. Fan curve (gotweaks64-first inside ApplyFanCurve).
    if (pr.fan[0] >= 0) {
        int curve[10];
        for (int i = 0; i < 10; i++) curve[i] = ClampI(pr.fan[i], 0, 100);
        SetFanSliders(curve);
        ApplyFanCurve();
        std::vector<long> fan, sensor;
        bool match = ReadFanTable(fan, sensor, true) && fan.size() >= 10;
        if (match) {
            int want = curve[0];
            for (int i = 0; i < 10; i++) {
                if (curve[i] > want) want = curve[i]; // non-decreasing
                if (fan[i] != want) match = false;
            }
        }
        step("fan-curve", match);
    }
    // 4. Full speed (skip the 3 s wait when already in state).
    if (pr.fullSpeed >= 0) {
        long feat = GetFeature(0x04020000);
        bool cur = feat == 1 || FanCoolingStatus() == 1;
        if (cur == (pr.fullSpeed != 0)) {
            Log("profile fullspeed already %d, skip", pr.fullSpeed);
            step("fullspeed", true);
        } else {
            SendMessageW(g_hFanCooling, BM_SETCHECK,
                         pr.fullSpeed ? BST_CHECKED : BST_UNCHECKED, 0);
            ApplyFanCooling(pr.fullSpeed != 0);
            long back = GetFeature(0x04020000);
            step("fullspeed", (back == 1) == (pr.fullSpeed != 0));
        }
    }
    // 5. FPS limit.
    if (pr.fps >= 0) {
        ApplyFpsLimit(pr.fps);
        step("fps-limit", g_fpsLimit == pr.fps);
    }
    // 6. Display.
    if (pr.resW > 0 && pr.resH > 0 && pr.hz > 0) {
        int w = 0, h = 0, hz = 0;
        ReadDisplayMode(&w, &h, &hz);
        if (w == pr.resW && h == pr.resH && hz == pr.hz) {
            Log("profile display already %dx%d@%d, skip", w, h, hz);
            step("display", true);
        } else {
            LONG r = ApplyDisplayMode(pr.resW, pr.resH, pr.hz);
            int rw = 0, rh = 0, rhz = 0;
            if (ReadDisplayMode(&rw, &rh, &rhz)) {
                g_curResW = rw; g_curResH = rh; g_curHz = rhz;
            }
            RefreshDisplayButtons();
            DockPanelRight("profile display"); // v2.6.0
            step("display", r == DISP_CHANGE_SUCCESSFUL &&
                 rw == pr.resW && rh == pr.resH && rhz == pr.hz);
        }
    }
    // 7. Brightness / volume / mute.
    if (pr.bright >= 0) {
        HRESULT hr = WriteBrightness(ClampI(pr.bright, 0, 100));
        SendMessageW(g_hBright, TBM_SETPOS, TRUE, ClampI(pr.bright, 0, 100));
        UpdateBrightLabel();
        step("brightness", SUCCEEDED(hr));
    }
    if (pr.vol >= 0) {
        bool ok = WriteVolume(ClampI(pr.vol, 0, 100));
        SendMessageW(g_hVol, TBM_SETPOS, TRUE, ClampI(pr.vol, 0, 100));
        UpdateVolLabel();
        step("volume", ok);
    }
    if (pr.mute >= 0) {
        bool ok = WriteMute(pr.mute != 0);
        SendMessageW(g_hMute, BM_SETCHECK,
                     pr.mute ? BST_CHECKED : BST_UNCHECKED, 0);
        step("mute", ok);
    }
    // 7b. Warm filter (v2.0.1 gamma ramp).
    if (pr.warmEnabled >= 0 || pr.warmIntensity >= 0) {
        if (pr.warmEnabled >= 0) g_warmEnabled = pr.warmEnabled != 0;
        if (pr.warmIntensity >= 0)
            g_warmIntensity = ClampI(pr.warmIntensity, 0, 100);
        WarmSyncUi();
        bool ok = WarmApply("profile");
        WarmSaveIni();
        step("warm-filter", ok);
    }
    // 8. Gamepad (HID writes; state kept in g_gp + ini).
    if (pr.gpVib >= 0) {
        if (pr.gpBright >= 0) g_gp.bright = ClampI(pr.gpBright, 0, 100);
        if (pr.gpR >= 0) { g_gp.r = pr.gpR; g_gp.g = pr.gpG; g_gp.b = pr.gpB; }
        if (pr.gpLMode >= 0) g_gp.lmode = ClampI(pr.gpLMode, 1, 4);
        if (pr.gpSpeed >= 0) g_gp.speed = ClampI(pr.gpSpeed, 0, 100);
        // Step success = every attempted HID write succeeded.
        // Skipped (-1) fields do not fail the step; g_gp.present
        // only reflects the status query, which may not answer
        // even when writes go through (v0.6 false failure).
        bool gpOk = GpApplyVib(ClampI(pr.gpVib, 0, 3), false);
        if (pr.gpLight >= 0) gpOk = GpApplyLightOn(pr.gpLight != 0) && gpOk;
        if (pr.gpTouch >= 0) gpOk = GpApplyTouch(pr.gpTouch != 0) && gpOk;
        if (pr.gpTpVib >= 0) gpOk = GpApplyTpVib(ClampI(pr.gpTpVib, 1, 4)) && gpOk;
        GpSaveIni(); GpSyncUi();
        Log("profile gamepad writes ok=%d present=%d", gpOk ? 1 : 0,
            g_gp.present ? 1 : 0);
        step("gamepad", gpOk);
    }
    // 9. v1.6 extras: remap/deadzones/Legion actions,
    // charge limit, Wi-Fi/Bluetooth, CPU Boost, mic mute.
    // Radios are only written when current state differs.
    if (pr.remap[0] >= 0 || pr.legion[0] >= 0 ||
        pr.legionLong[0] >= 0) {
        bool ok = true;
        for (int i = 0; i < 5; i++) {
            if (pr.remap[i] < 0) continue;
            int a = ClampI(pr.remap[i], 0, REMAP_N - 1);
            if (GpWriteRemap(i, a)) g_gp.remap[i] = a; else ok = false;
            Sleep(50);
        }
        if (pr.dzL >= 0) {
            SendMessageW(g_hGpDzL, TBM_SETPOS, TRUE, ClampI(pr.dzL, 0, 50));
            ok = GpApplyDeadzone(true, ClampI(pr.dzL, 0, 50)) && ok;
        }
        if (pr.dzR >= 0) {
            SendMessageW(g_hGpDzR, TBM_SETPOS, TRUE, ClampI(pr.dzR, 0, 50));
            ok = GpApplyDeadzone(false, ClampI(pr.dzR, 0, 50)) && ok;
        }
        for (int i = 0; i < 2; i++) {
            if (pr.legion[i] >= 0) {
                g_gp.legion[i] = ClampI(pr.legion[i], 0, LEGION_N - 1);
                IniSetInt("legion", i == 0 ? "l" : "r", g_gp.legion[i]);
            }
            if (pr.legionLong[i] >= 0) {
                g_gp.legionLong[i] = ClampI(pr.legionLong[i], 0, LEGION_N - 1);
                IniSetInt("legion", i == 0 ? "l_long" : "r_long",
                          g_gp.legionLong[i]);
            }
        }
        RemapSaveIni(); GpSaveIni();
        RemapSyncLabels(); LegionSyncLabels(); GpSyncUi();
        MacroHookUpdate();
        step("remap/legion", ok);
    }
    // 9c. Stick cursor (v2.6.3, software state only).
    if (pr.scEnabled >= 0 || pr.scSensX >= 0 || pr.scActBtn >= 0 ||
        pr.scClicks >= 0) {
        if (pr.scEnabled >= 0) g_sc.enabled = pr.scEnabled ? 1 : 0;
        if (pr.scStick >= 0) g_sc.stick = pr.scStick ? 1 : 0;
        if (pr.scSensX >= 0) g_sc.sensX = ClampLong(pr.scSensX, 0, 300);
        if (pr.scSensY >= 0) g_sc.sensY = ClampLong(pr.scSensY, 0, 300);
        if (pr.scDz >= 0) g_sc.deadzone = ClampLong(pr.scDz, 0, 50);
        if (pr.scActBtn >= 0) g_sc.actBtn = ClampLong(pr.scActBtn, 0, 7);
        if (pr.scActMode >= 0) g_sc.actMode = pr.scActMode ? 1 : 0;
        if (pr.scActDelay >= 0) g_sc.actDelay = ClampLong(pr.scActDelay, 0, 30);
        if (pr.scClicks >= 0) g_sc.clicks = ClampLong(pr.scClicks, 0, 2);
        StickCursorSaveIni(); StickCursorSyncUi();
        Log("profile stick cursor enabled=%ld stick=%ld sens=%ld/%ld act=%ld mode=%ld delay=%ld clicks=%ld",
            g_sc.enabled, g_sc.stick, g_sc.sensX, g_sc.sensY,
            g_sc.actBtn, g_sc.actMode, g_sc.actDelay, g_sc.clicks);
        step("stick-cursor", true);
    }
    // 9d. Overlay style (v2.6.5, software state only; the
    //     stored layout is preserved, Deck renders on top).
    if (pr.ovStyle >= 0) {
        AcquireSRWLockExclusive(&g_ovLock);
        g_ov.style = ClampI(pr.ovStyle, 0, 1);
        ReleaseSRWLockExclusive(&g_ovLock);
        OvApplyState("profile overlay style");
        Log("profile overlay style=%d", OvCfgCopy().style);
        step("overlay-style", true);
    }
    if (pr.chargeLimit >= 0) {
        long cur = ReadChargeLimit();
        if (cur == pr.chargeLimit) {
            Log("profile charge limit already %d, skip", pr.chargeLimit);
            step("charge-limit", true);
        } else {
            ApplyChargeLimit(pr.chargeLimit != 0);
            step("charge-limit", ReadChargeLimit() == pr.chargeLimit);
        }
    }
    if (pr.wifi >= 0) {
        bool cur = false; bool readOk = ReadWifi(&cur);
        if (readOk && cur == (pr.wifi != 0)) {
            Log("profile wifi already %d, skip", pr.wifi);
            step("wifi", true);
        } else {
            bool ok = WriteWifi(pr.wifi != 0);
            Sleep(500);
            bool actual = false; readOk = ReadWifi(&actual);
            if (g_hWifi && readOk)
                SendMessageW(g_hWifi, BM_SETCHECK,
                             actual ? BST_CHECKED : BST_UNCHECKED, 0);
            step("wifi", ok && readOk && actual == (pr.wifi != 0));
        }
    }
    if (pr.bt == 0) {
        // v1.7.1: never restore Bluetooth OFF from a profile or
        // saved settings — driver-level radio-off can make the
        // device vanish from PnP after reboot. Only manual
        // toggle may turn it off. Restoring ON stays allowed.
        Log("profile bluetooth off skipped (safety v1.7.1)");
        bool cur = false;
        if (ReadBluetooth(&cur) && g_hBt)
            SendMessageW(g_hBt, BM_SETCHECK,
                         cur ? BST_CHECKED : BST_UNCHECKED, 0);
        step("bluetooth", true);
    } else if (pr.bt > 0) {
        bool cur = false; bool readOk = ReadBluetooth(&cur);
        if (readOk && cur == (pr.bt != 0)) {
            Log("profile bluetooth already %d, skip", pr.bt);
            step("bluetooth", true);
        } else {
            bool ok = WriteBluetooth(pr.bt != 0);
            Sleep(500);
            bool actual = false; readOk = ReadBluetooth(&actual);
            if (g_hBt)
                SendMessageW(g_hBt, BM_SETCHECK,
                             (ok ? pr.bt != 0 : actual)
                                 ? BST_CHECKED : BST_UNCHECKED, 0);
            step("bluetooth", ok && (!readOk || actual == (pr.bt != 0)));
        }
    }
    if (pr.boost >= 0) {
        bool ok = WritePowerSetting(GUID_BOOST, pr.boost ? 1 : 0,
                                    "PERFBOOSTMODE");
        DWORD back = 0xFFFFFFFF; ReadPowerSetting(GUID_BOOST, &back);
        if (g_hBoost)
            SendMessageW(g_hBoost, BM_SETCHECK,
                         pr.boost ? BST_CHECKED : BST_UNCHECKED, 0);
        step("boost", ok && (int)back == pr.boost);
    }
    if (pr.micMute >= 0) {
        bool actual = false;
        bool ok = WriteMicMute(pr.micMute != 0, &actual);
        if (g_hSysMic)
            SendMessageW(g_hSysMic, BM_SETCHECK,
                         actual ? BST_CHECKED : BST_UNCHECKED, 0);
        step("mic-mute", ok && actual == (pr.micMute != 0));
    }
    // v1.9.4: panel must show the applied state, not stale controls.
    RefreshAllPanelUi(ToUtf8(label).c_str());
    Log("profile apply (%s) done ok=%d fail=%d",
        ToUtf8(label).c_str(), okSteps, failSteps);
    std::wstring kv = AppliedKeyValues();
    wchar_t b[256];
    if (failSteps == 0)
        swprintf(b, 256, T(L"%s применён: %s"), label, kv.c_str());
    else
        swprintf(b, 256, T(L"%s применён частично (%d ок, %d не удалось): %s"),
                 label, okSteps, failSteps, kv.c_str());
    SetStatus(b);
}

// ---------- auto profile per game (v1.9.3) ----------
// Bindings in lunacontrol.ini [autoprofile]: enabled=0/1 plus
// one line per game, exe-name=slot (1-4), e.g.
//   warframe.x64.exe=2
// A 2 s timer watches the foreground process. When a bound
// game takes the foreground, the current state is captured as
// the pre-game snapshot and the bound profile is applied.
// Alt-tab does not restore anything: restore happens only
// when the game process actually exits. A manual profile
// apply overrides auto for that game session (until the game
// process exits); the exit restore still returns the
// pre-game snapshot. Checkbox off disables watcher actions.
struct AutoBinding { std::wstring exe; int slot; }; // exe lower-case
static std::vector<AutoBinding> g_autoBind;
static bool g_autoEnabled = false;
static std::wstring g_autoActiveExe; // game auto-applied for
static DWORD g_autoActivePid = 0;
static int g_autoActiveSlot = -1;
static Profile g_autoPreGame;
static bool g_autoPreTaken = false;
static std::wstring g_autoOverrideExe; // manual apply override
static DWORD g_autoOverridePid = 0;

static std::wstring LowerW(std::wstring v) {
    for (auto& ch : v) ch = (wchar_t)towlower(ch);
    return v;
}
static std::wstring ExeBaseName(const std::wstring& path) {
    size_t pos = path.find_last_of(L"\\/");
    return LowerW(pos == std::wstring::npos ? path : path.substr(pos + 1));
}
// Exe name (lower-case) + pid for a window, "" if unreadable.
static std::wstring WindowExeName(HWND w, DWORD* pidOut) {
    if (pidOut) *pidOut = 0;
    if (!w || !IsWindow(w)) return L"";
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (!pid) return L"";
    if (pidOut) *pidOut = pid;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return L"";
    wchar_t buf[MAX_PATH] = {};
    DWORD n = MAX_PATH;
    std::wstring name;
    if (QueryFullProcessImageNameW(h, 0, buf, &n) && buf[0])
        name = ExeBaseName(buf);
    CloseHandle(h);
    return name;
}
static bool AutoExeExcluded(const std::wstring& exe) {
    if (exe.empty()) return true;
    if (exe == ExeBaseName(ExePath())) return true; // ourselves
    static const wchar_t* skip[] = {
        L"explorer.exe", L"dwm.exe", L"shellexperiencehost.exe",
        L"startmenuexperiencehost.exe", L"searchhost.exe",
        L"textinputhost.exe", L"applicationframehost.exe",
        L"systemsettings.exe", L"taskmgr.exe", L"csrss.exe",
        L"winlogon.exe", L"fontdrvhost.exe", L"sihost.exe",
        L"runtimebroker.exe", L"ctfmon.exe", L"conhost.exe"};
    for (auto e : skip) if (exe == e) return true;
    return false;
}
static bool ProcessAlive(DWORD pid, const std::wstring& exe) {
    if (!pid) return false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION |
                           SYNCHRONIZE, FALSE, pid);
    if (!h) return false;
    DWORD ec = 0;
    bool alive = GetExitCodeProcess(h, &ec) && ec == STILL_ACTIVE;
    if (alive && !exe.empty()) {
        // Guard against pid reuse by an unrelated process.
        wchar_t buf[MAX_PATH] = {};
        DWORD n = MAX_PATH;
        if (QueryFullProcessImageNameW(h, 0, buf, &n) && buf[0] &&
            ExeBaseName(buf) != exe)
            alive = false;
    }
    CloseHandle(h);
    return alive;
}
static void AutoSaveIni() {
    std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
    // Rewrite the whole section so removed bindings vanish.
    WritePrivateProfileStringW(L"autoprofile", nullptr, nullptr,
                               ini.c_str());
    WritePrivateProfileStringW(L"autoprofile", L"enabled",
                               g_autoEnabled ? L"1" : L"0", ini.c_str());
    for (auto& b : g_autoBind) {
        wchar_t v[8]; swprintf(v, 8, L"%d", b.slot + 1);
        WritePrivateProfileStringW(L"autoprofile", b.exe.c_str(), v,
                                   ini.c_str());
    }
    Log("autoprofile saved enabled=%d bindings=%d",
        g_autoEnabled ? 1 : 0, (int)g_autoBind.size());
}
static void LoadAutoProfile() {
    std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
    g_autoEnabled =
        GetPrivateProfileIntW(L"autoprofile", L"enabled", 0,
                              ini.c_str()) != 0;
    g_autoBind.clear();
    static wchar_t buf[8192];
    DWORD n = GetPrivateProfileSectionW(L"autoprofile", buf,
                                        8192, ini.c_str());
    if (n > 0) {
        for (const wchar_t* p = buf; *p; p += wcslen(p) + 1) {
            std::wstring line = p;
            size_t eq = line.find(L'=');
            if (eq == std::wstring::npos) continue;
            std::wstring key = LowerW(line.substr(0, eq));
            int slot = _wtoi(line.c_str() + eq + 1) - 1;
            if (key == L"enabled" || key.empty()) continue;
            if (slot < 0 || slot >= PROFILE_COUNT) continue;
            g_autoBind.push_back({key, slot});
        }
    }
    Log("autoprofile loaded enabled=%d bindings=%d",
        g_autoEnabled ? 1 : 0, (int)g_autoBind.size());
    for (auto& b : g_autoBind)
        Log("autoprofile binding %s -> profile %d",
            ToUtf8(b.exe.c_str()).c_str(), b.slot + 1);
}
static void RefreshAutoProfileUi() {
    if (g_hAutoEnable)
        SendMessageW(g_hAutoEnable, BM_SETCHECK,
                     g_autoEnabled ? BST_CHECKED : BST_UNCHECKED, 0);
    if (g_hAutoSelVal) {
        SetWindowTextW(g_hAutoSelVal,
                       ProfileDisplayName(g_autoSel).c_str());
        InvalidateRect(g_hAutoSelVal, nullptr, TRUE);
    }
    if (g_hProfNameEdit)
        SendMessageW(g_hProfNameEdit, EM_SETCUEBANNER, TRUE,
                     (LPARAM)T(L"Имя профиля"));
    if (g_hAutoList) {
        std::wstring txt;
        if (g_autoBind.empty()) {
            txt = T(L"Привязок нет");
        } else {
            for (size_t i = 0; i < g_autoBind.size(); i++) {
                if (i >= 4) { txt += L"\n…"; break; }
                if (!txt.empty()) txt += L"\n";
                wchar_t b[160];
                swprintf(b, 160, L"%s → %s", g_autoBind[i].exe.c_str(),
                         ProfileDisplayName(g_autoBind[i].slot).c_str());
                txt += b;
            }
        }
        SetWindowTextW(g_hAutoList, txt.c_str());
        InvalidateRect(g_hAutoList, nullptr, TRUE);
    }
}
// v1.9.4: rename the selected slot (shared selector with
// auto-profile binding). Name lives in lunacontrol-profiles.ini
// [profileN] name=..., max 24 chars; empty resets to default.
static void SyncProfileNameEdit() {
    if (g_hProfNameEdit)
        SetWindowTextW(g_hProfNameEdit,
                       g_profiles[g_autoSel].name.c_str());
}
static void RenameProfileSelected() {
    wchar_t buf[64] = {};
    if (g_hProfNameEdit) GetWindowTextW(g_hProfNameEdit, buf, 64);
    std::wstring name = buf;
    // Trim and strip ini-hostile characters.
    std::wstring clean;
    for (wchar_t ch : name) {
        if (ch == L'=' || ch == L';' || ch == L'[' || ch == L']' ||
            ch == L'\r' || ch == L'\n') continue;
        clean += ch;
    }
    size_t b0 = clean.find_first_not_of(L" \t");
    size_t b1 = clean.find_last_not_of(L" \t");
    name = (b0 == std::wstring::npos)
               ? L"" : clean.substr(b0, b1 - b0 + 1);
    if (name.size() > 24) name.resize(24);
    g_profiles[g_autoSel].name = name;
    char sec[16]; snprintf(sec, sizeof(sec), "profile%d", g_autoSel + 1);
    std::wstring wsec(sec, sec + strlen(sec));
    BOOL ok = WritePrivateProfileStringW(
        wsec.c_str(), L"name", name.empty() ? nullptr : name.c_str(),
        ProfilesIniPath().c_str());
    Log("profile %d renamed to '%s' ok=%d", g_autoSel + 1,
        ToUtf8(name.c_str()).c_str(), ok ? 1 : 0);
    SyncProfileNameEdit();
    RefreshProfilesSection();
    RefreshAutoProfileUi();
    wchar_t b[160];
    if (name.empty())
        swprintf(b, 160, T(L"Имя сброшено: %s"),
                 ProfileDisplayName(g_autoSel).c_str());
    else
        swprintf(b, 160, T(L"Профиль переименован: %s"), name.c_str());
    SetStatus(b);
}
static void AutoBindCurrentGame() {
    // Panel is usually open over the game, so the foreground
    // window is the panel itself; g_lastFg holds the game.
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    std::wstring exe;
    if (fg && fg != g_hwnd && !IsChild(g_hwnd, fg))
        exe = WindowExeName(fg, &pid);
    if (AutoExeExcluded(exe) && g_lastFg)
        exe = WindowExeName(g_lastFg, &pid);
    if (AutoExeExcluded(exe)) {
        SetStatus(T(L"Сначала запусти игру и открой панель поверх неё"));
        Log("autoprofile bind: no game foreground exe=%s",
            ToUtf8(exe.c_str()).c_str());
        return;
    }
    if (!g_profiles[g_autoSel].filled) {
        wchar_t b[160];
        swprintf(b, 160,
                 T(L"%s пустой — сначала «Сохранить текущие»"),
                 ProfileDisplayName(g_autoSel).c_str());
        SetStatus(b);
        Log("autoprofile bind refused: profile %d empty",
            g_autoSel + 1);
        return;
    }
    for (auto& b : g_autoBind)
        if (b.exe == exe) b.slot = g_autoSel;
    bool found = false;
    for (auto& b : g_autoBind) if (b.exe == exe) found = true;
    if (!found) g_autoBind.push_back({exe, g_autoSel});
    if (!g_autoEnabled) g_autoEnabled = true; // binding implies on
    AutoSaveIni();
    RefreshAutoProfileUi();
    wchar_t b[256];
    swprintf(b, 256, T(L"Привязка: %s → %s"),
             exe.c_str(), ProfileDisplayName(g_autoSel).c_str());
    SetStatus(b);
    Log("autoprofile bind %s -> profile %d (pid=%lu)",
        ToUtf8(exe.c_str()).c_str(), g_autoSel + 1, pid);
}
static void AutoUnbindSelected() {
    int before = (int)g_autoBind.size();
    g_autoBind.erase(
        std::remove_if(g_autoBind.begin(), g_autoBind.end(),
                       [&](const AutoBinding& b) {
                           return b.slot == g_autoSel;
                       }),
        g_autoBind.end());
    int removed = before - (int)g_autoBind.size();
    wchar_t b[160];
    if (removed > 0) {
        AutoSaveIni();
        RefreshAutoProfileUi();
        swprintf(b, 160, T(L"Привязка удалена: %s"),
                 ProfileDisplayName(g_autoSel).c_str());
    } else {
        swprintf(b, 160, T(L"У %s нет привязки"),
                 ProfileDisplayName(g_autoSel).c_str());
    }
    SetStatus(b);
    Log("autoprofile unbind profile %d removed=%d",
        g_autoSel + 1, removed);
}
static void AutoSetEnabled(bool on) {
    g_autoEnabled = on;
    if (!on && g_autoActivePid) {
        // Watcher off: drop session state, keep current settings
        // (no restore action while disabled).
        Log("autoprofile disabled during %s session, state cleared",
            ToUtf8(g_autoActiveExe.c_str()).c_str());
        g_autoActiveExe.clear(); g_autoActivePid = 0;
        g_autoActiveSlot = -1; g_autoPreTaken = false;
    }
    AutoSaveIni();
    RefreshAutoProfileUi();
    SetStatus(on ? T(L"Автопрофиль включён")
                 : T(L"Автопрофиль выключен"));
    Log("autoprofile enabled=%d", on ? 1 : 0);
}
// Manual profile apply overrides auto for that game session.
static void AutoNoteManualApply(int slot) {
    DWORD pid = 0;
    std::wstring exe;
    if (g_autoActivePid) {
        exe = g_autoActiveExe; pid = g_autoActivePid;
    } else {
        MacroHoldReleaseAll(1, "panel open");
        HWND fg = GetForegroundWindow();
        if (fg && fg != g_hwnd && !IsChild(g_hwnd, fg))
            exe = WindowExeName(fg, &pid);
        if (AutoExeExcluded(exe) && g_lastFg)
            exe = WindowExeName(g_lastFg, &pid);
        if (AutoExeExcluded(exe)) { exe.clear(); pid = 0; }
    }
    if (!exe.empty() && pid) {
        g_autoOverrideExe = exe;
        g_autoOverridePid = pid;
        Log("autoprofile manual override: profile %d for %s pid=%lu",
            slot + 1, ToUtf8(exe.c_str()).c_str(), pid);
    }
}
static void AutoProfileTick() {
    if (!g_autoEnabled) return;
    // Manual override expires with the game process.
    if (g_autoOverridePid &&
        !ProcessAlive(g_autoOverridePid, g_autoOverrideExe)) {
        Log("autoprofile manual override expired (%s exited)",
            ToUtf8(g_autoOverrideExe.c_str()).c_str());
        g_autoOverrideExe.clear(); g_autoOverridePid = 0;
    }
    // Active game: alt-tab must not restore; only exit does.
    if (g_autoActivePid) {
        if (ProcessAlive(g_autoActivePid, g_autoActiveExe)) return;
        Log("autoprofile game exited %s pid=%lu slot=%d restore=%d",
            ToUtf8(g_autoActiveExe.c_str()).c_str(),
            g_autoActivePid, g_autoActiveSlot + 1,
            g_autoPreTaken ? 1 : 0);
        bool restore = g_autoPreTaken;
        Profile pre = g_autoPreGame;
        g_autoActiveExe.clear(); g_autoActivePid = 0;
        g_autoActiveSlot = -1; g_autoPreTaken = false;
        if (restore) {
            ApplyProfileData(pre, T(L"До игры"));
            wchar_t b[256];
            swprintf(b, 256,
                     T(L"Игра закрыта — вернул настройки до игры: %s"),
                     AppliedKeyValues().c_str());
            SetStatus(b);
        }
        return;
    }
    HWND fg = GetForegroundWindow();
    if (!fg || fg == g_hwnd || IsChild(g_hwnd, fg)) return;
    DWORD pid = 0;
    std::wstring exe = WindowExeName(fg, &pid);
    if (AutoExeExcluded(exe) || !pid) return;
    int slot = -1;
    for (auto& b : g_autoBind) if (b.exe == exe) slot = b.slot;
    if (slot < 0) return;
    if (g_autoOverridePid == pid && g_autoOverrideExe == exe)
        return; // manual choice wins until game restart
    // Mark session first so an empty profile cannot spam apply
    // attempts every 2 s; exit clears the mark.
    g_autoActiveExe = exe; g_autoActivePid = pid;
    g_autoActiveSlot = slot; g_autoPreTaken = false;
    if (!g_profiles[slot].filled) {
        Log("autoprofile %s -> profile %d empty, skip apply",
            ToUtf8(exe.c_str()).c_str(), slot + 1);
        return;
    }
    g_autoPreGame = CaptureCurrentProfile("autoprofile pre-game");
    g_autoPreTaken = true;
    Log("autoprofile apply %s pid=%lu -> profile %d",
        ToUtf8(exe.c_str()).c_str(), pid, slot + 1);
    std::wstring label = ProfileDisplayName(slot);
    ApplyProfileData(g_profiles[slot], label.c_str());
    wchar_t b[320];
    swprintf(b, 320, T(L"Автопрофиль: %s → %s · %s"),
             exe.c_str(), label.c_str(), AppliedKeyValues().c_str());
    SetStatus(b);
}

// ---------- game session recorder + recommendations (v2.3.0) ----------
// No-assistant line: plain statistics and rules, no model.
// Samples once a second only while the game is foreground
// (Alt-Tab pauses), summary per session in Sessions\ beside
// the exe, last 50 kept. Recommendations need several
// summaries of the same game and always cite their numbers;
// they only advise, never change settings.
struct SessSummary {
    std::wstring file;      // summary file name
    std::wstring game;      // exe name, lower-case
    std::wstring date;      // "2026-12-28 19:05"
    long long startUnix = 0;
    int durationSec = 0;
    int samples = 0;
    double fpsAvg = -1, fpsMin = -1, below30 = -1, below60 = -1;
    double ftAvg = -1, ftStd = -1;
    double fpsFirst = -1, fpsSecond = -1; // halves
    double cpuTempAvg = -1, cpuTempMax = -1;
    double gpuTempAvg = -1, gpuTempMax = -1;
    double cpuLoadAvg = -1, gpuLoadAvg = -1;
    double powerAvg = -1, powerNearSpl = -1; // fraction 0..1
    double fanAvg = -1, fanMax = -1;
    int battStart = -1, battEnd = -1;
    double acFrac = -1;     // fraction of samples on AC
    long mode = -1;
    int spl = -1, sppt = -1, fppt = -1;
    int epp = -1, fpsLimit = -1, threads = -1;
    std::wstring compare;   // filled at save time, may be empty
};
static bool g_sessEnabled = true;
static std::vector<SessSummary> g_sessList; // newest first
static int g_sessSel = 0;
static HWND g_hSessEnable = nullptr, g_hSessStatus = nullptr;
static HWND g_hSessList = nullptr, g_hSessSummary = nullptr;
static HWND g_hSessRec = nullptr, g_hSessSelVal = nullptr;
static HWND g_hSessSummaryTitle = nullptr, g_hSessRecTitle = nullptr;
static HWND g_hSessPrevBtn = nullptr, g_hSessNextBtn = nullptr;
static HWND g_hSessFolderBtn = nullptr, g_hSessDeleteBtn = nullptr;
static HWND g_hSessGameVal = nullptr, g_hSessExclVal = nullptr;
// v2.4.4 manual lists: user-marked games and user exclusions.
// Marking never starts a session by itself (FPS frames do);
// exclusion beats marking and frames.
static std::vector<std::wstring> g_sessGames, g_sessExcludes;
static int g_sessGameSel = 0, g_sessExclSel = 0;
static bool SessInList(const std::vector<std::wstring>& v,
                       const std::wstring& exe) {
    for (auto& e : v) if (e == exe) return true;
    return false;
}
static void SessSaveLists() {
    std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
    auto join = [](const std::vector<std::wstring>& v) {
        std::wstring out;
        for (auto& e : v) { if (!out.empty()) out += L";"; out += e; }
        return out;
    };
    WritePrivateProfileStringW(L"sessions", L"games",
                               join(g_sessGames).c_str(), ini.c_str());
    WritePrivateProfileStringW(L"sessions", L"excludes",
                               join(g_sessExcludes).c_str(), ini.c_str());
    Log("session lists saved games=%d excludes=%d",
        (int)g_sessGames.size(), (int)g_sessExcludes.size());
}
static std::vector<std::wstring> SessParseList(const wchar_t* key) {
    std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
    wchar_t buf[4096] = {};
    GetPrivateProfileStringW(L"sessions", key, L"", buf, 4096,
                             ini.c_str());
    std::vector<std::wstring> out;
    std::wstring cur;
    for (const wchar_t* q = buf; ; q++) {
        if (*q == L';' || *q == 0) {
            std::wstring e = LowerW(cur);
            if (!e.empty() && !SessInList(out, e)) out.push_back(e);
            cur.clear();
            if (!*q) break;
        } else cur += *q;
    }
    return out;
}
static void RefreshSessionsUi();
static void ApplyAppearanceLayout(); // v2.4.4 dynamic session heights

static std::wstring SessionsDir() {
    return ExeDir() + L"\\Sessions";
}
static std::wstring SessWiden(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
    return w;
}
static double SessParseD(const std::string& v, double def) {
    if (v.empty() || v == "na") return def;
    return atof(v.c_str());
}
static bool SessParseSummary(const std::wstring& path,
                             const std::wstring& name,
                             SessSummary& out) {
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    std::string data;
    char buf[4096]; size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) data.append(buf, n);
    fclose(f);
    out = SessSummary();
    out.file = name;
    size_t pos = 0;
    while (pos < data.size()) {
        size_t eol = data.find('\n', pos);
        std::string line = data.substr(pos, eol == std::string::npos
                                       ? std::string::npos : eol - pos);
        pos = eol == std::string::npos ? data.size() : eol + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (k == "game") out.game = SessWiden(v);
        else if (k == "date") out.date = SessWiden(v);
        else if (k == "start_unix") out.startUnix = atoll(v.c_str());
        else if (k == "duration_sec") out.durationSec = atoi(v.c_str());
        else if (k == "samples") out.samples = atoi(v.c_str());
        else if (k == "fps_avg") out.fpsAvg = SessParseD(v, -1);
        else if (k == "fps_min") out.fpsMin = SessParseD(v, -1);
        else if (k == "below30_pct") out.below30 = SessParseD(v, -1);
        else if (k == "below60_pct") out.below60 = SessParseD(v, -1);
        else if (k == "ft_avg_ms") out.ftAvg = SessParseD(v, -1);
        else if (k == "ft_std_ms") out.ftStd = SessParseD(v, -1);
        else if (k == "fps_first_half") out.fpsFirst = SessParseD(v, -1);
        else if (k == "fps_second_half") out.fpsSecond = SessParseD(v, -1);
        else if (k == "cpu_temp_avg") out.cpuTempAvg = SessParseD(v, -1);
        else if (k == "cpu_temp_max") out.cpuTempMax = SessParseD(v, -1);
        else if (k == "gpu_temp_avg") out.gpuTempAvg = SessParseD(v, -1);
        else if (k == "gpu_temp_max") out.gpuTempMax = SessParseD(v, -1);
        else if (k == "cpu_load_avg") out.cpuLoadAvg = SessParseD(v, -1);
        else if (k == "gpu_load_avg") out.gpuLoadAvg = SessParseD(v, -1);
        else if (k == "power_avg_w") out.powerAvg = SessParseD(v, -1);
        else if (k == "power_near_spl_frac") out.powerNearSpl = SessParseD(v, -1);
        else if (k == "fan_avg") out.fanAvg = SessParseD(v, -1);
        else if (k == "fan_max") out.fanMax = SessParseD(v, -1);
        else if (k == "batt_start") out.battStart = atoi(v.c_str());
        else if (k == "batt_end") out.battEnd = atoi(v.c_str());
        else if (k == "ac_frac") out.acFrac = SessParseD(v, -1);
        else if (k == "mode") out.mode = atol(v.c_str());
        else if (k == "spl") out.spl = atoi(v.c_str());
        else if (k == "sppt") out.sppt = atoi(v.c_str());
        else if (k == "fppt") out.fppt = atoi(v.c_str());
        else if (k == "epp") out.epp = atoi(v.c_str());
        else if (k == "fps_limit") out.fpsLimit = atoi(v.c_str());
        else if (k == "threads") out.threads = atoi(v.c_str());
        else if (k == "compare") out.compare = SessWiden(v);
    }
    return !out.game.empty() && out.durationSec > 0;
}
static void SessCleanupOld() {
    // Keep last 50 summaries (and their CSV twins).
    std::wstring pat = SessionsDir() + L"\\session-*.txt";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    std::vector<std::wstring> names;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            names.push_back(fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(names.begin(), names.end()); // timestamped names
    while (names.size() > 50) {
        std::wstring old = names.front();
        names.erase(names.begin());
        DeleteFileW((SessionsDir() + L"\\" + old).c_str());
        std::wstring csv = old;
        if (csv.size() > 4) csv.replace(csv.size() - 4, 4, L".csv");
        DeleteFileW((SessionsDir() + L"\\" + csv).c_str());
        Log("session cleanup removed %s", ToUtf8(old.c_str()).c_str());
    }
}
static void SessLoadList() {
    g_sessList.clear();
    std::wstring pat = SessionsDir() + L"\\session-*.txt";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat.c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        std::vector<std::wstring> names;
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                names.push_back(fd.cFileName);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        std::sort(names.begin(), names.end(),
                  [](const std::wstring& a, const std::wstring& b) {
                      return a > b;
                  });
        for (auto& nm : names) {
            SessSummary s;
            if (SessParseSummary(SessionsDir() + L"\\" + nm, nm, s))
                g_sessList.push_back(s);
        }
    }
    if (g_sessSel >= (int)g_sessList.size()) g_sessSel = 0;
    Log("sessions loaded=%d dir=%s", (int)g_sessList.size(),
        ToUtf8(SessionsDir().c_str()).c_str());
}

// --- recommendations (rules over summaries of one game) ---
static std::vector<const SessSummary*> SessOfGame(
        const std::wstring& game) {
    std::vector<const SessSummary*> v;
    for (auto& s : g_sessList) if (s.game == game) v.push_back(&s);
    return v; // newest first
}
static double SessAvgOf(const std::vector<const SessSummary*>& v,
                        double SessSummary::*field, int maxN,
                        int* countOut = nullptr) {
    double sum = 0; int n = 0;
    for (auto s : v) {
        if (n >= maxN) break;
        double x = s->*field;
        if (x >= 0) { sum += x; n++; }
    }
    if (countOut) *countOut = n;
    return n ? sum / n : -1;
}
static std::wstring SessRecommendations(const std::wstring& game) {
    std::wstring out;
    auto add = [&](const std::wstring& line) {
        if (!out.empty()) out += L"\n";
        out += L"• " + line;
    };
    if (game.empty()) {
        return T(L"Пока нет записанных сессий. Запусти игру минимум на минуту, сводка появится здесь.");
    }
    auto v = SessOfGame(game);
    int n = (int)v.size();
    wchar_t b[512];
    if (n < 3) {
        swprintf(b, 512,
                 T(L"Данных мало: сессий этой игры %d, для трендов нужно ещё %d. Ниже только явные упоры."),
                 n, 3 - n);
        add(b);
    }
    const SessSummary& last = *v[0];
    double tempMax = std::max(last.cpuTempMax, last.gpuTempMax);
    // 1) thermal ceiling + second-half FPS drop (1-2 sessions ok)
    if (tempMax >= 85 && last.fpsFirst > 0 && last.fpsSecond > 0 &&
        last.fpsSecond < last.fpsFirst * 0.92) {
        swprintf(b, 512,
                 T(L"Упор в температуру: максимум %.0f°C, FPS второй половины %.0f против %.0f в первой. Попробуй пресет кулера «Игровой» или лимит на шаг ниже."),
                 tempMax, last.fpsSecond, last.fpsFirst);
        add(b);
    }
    // 2) power pinned at SPL with thermal headroom
    if (last.powerNearSpl >= 0.7 && last.spl > 0 &&
        tempMax >= 0 && tempMax <= 78) {
        swprintf(b, 512,
                 T(L"Мощность упирается в лимит: %.0f%% времени у SPL %d Вт, а температура не выше %.0f°C. Есть запас, попробуй лимит %d Вт и сравни следующую сессию."),
                 last.powerNearSpl * 100.0, last.spl, tempMax,
                 last.spl + 3);
        add(b);
    }
    // 3) FPS limit == average with ragged frame time
    if (last.fpsLimit > 0 && last.fpsAvg > 0 &&
        last.fpsAvg >= last.fpsLimit - 2 && last.ftStd >= 4.0) {
        int below = last.fpsLimit >= 60 ? last.fpsLimit - 5
                    : last.fpsLimit - 3;
        swprintf(b, 512,
                 T(L"Лимит FPS мешает ровности: средний FPS %.0f при лимите %d, разброс frame time %.1f мс. Попробуй лимит %d, картинка может стать ровнее."),
                 last.fpsAvg, last.fpsLimit, last.ftStd, below);
        add(b);
    }
    // 4) CPU bound: low GPU load, low FPS, dips
    if (last.gpuLoadAvg >= 0 && last.gpuLoadAvg < 75 &&
        last.fpsAvg > 0 && last.fpsAvg < 55 &&
        last.below30 >= 5) {
        swprintf(b, 512,
                 T(L"Похоже на упор в процессор: GPU загружена в среднем на %.0f%%, средний FPS %.0f, ниже 30 FPS %.0f%% времени. Попробуй EPP ближе к CPU или больше потоков."),
                 last.gpuLoadAvg, last.fpsAvg, last.below30);
        add(b);
    }
    // 5) GPU bound with headroom
    if (last.gpuLoadAvg >= 97 && tempMax >= 0 && tempMax <= 80 &&
        last.fpsAvg > 0) {
        swprintf(b, 512,
                 T(L"Упор в графику: GPU в среднем %.0f%%, температура не выше %.0f°C, средний FPS %.0f. Поможет лимит повыше или разрешение/FSR полегче."),
                 last.gpuLoadAvg, tempMax, last.fpsAvg);
        add(b);
    }
    // 6) battery: fast drain off AC
    if (last.acFrac >= 0 && last.acFrac < 0.2 &&
        last.battStart > 0 && last.battEnd >= 0 &&
        last.durationSec >= 600) {
        double drainPerHour = (last.battStart - last.battEnd) * 3600.0 /
                              last.durationSec;
        if (drainPerHour >= 35) {
            swprintf(b, 512,
                     T(L"От батареи расход быстрый: %d%% → %d%% за %d мин, около %.0f%% в час. Для батареи попробуй отдельный профиль с лимитом пониже и лимитом FPS."),
                     last.battStart, last.battEnd,
                     last.durationSec / 60, drainPerHour);
            add(b);
        }
    }
    if (n >= 3) {
        // 7) wasted power: higher SPL group vs lower SPL group
        double fpsHi = -1, fpsLo = -1, tempHi = -1, tempLo = -1;
        int splHi = -1, splLo = -1, nHi = 0, nLo = 0;
        for (auto s : v) if (s->spl > 0) {
            if (splHi < 0 || s->spl > splHi) splHi = s->spl;
            if (splLo < 0 || s->spl < splLo) splLo = s->spl;
        }
        if (splHi > splLo && splLo > 0) {
            double sF = 0, sT = 0;
            for (auto s : v) if (s->spl == splHi && s->fpsAvg > 0) {
                sF += s->fpsAvg; nHi++;
                double t = std::max(s->cpuTempMax, s->gpuTempMax);
                if (t > 0) sT += t;
            }
            if (nHi) { fpsHi = sF / nHi; tempHi = sT / nHi; }
            sF = 0; sT = 0;
            for (auto s : v) if (s->spl == splLo && s->fpsAvg > 0) {
                sF += s->fpsAvg; nLo++;
                double t = std::max(s->cpuTempMax, s->gpuTempMax);
                if (t > 0) sT += t;
            }
            if (nLo) { fpsLo = sF / nLo; tempLo = sT / nLo; }
            if (fpsHi > 0 && fpsLo > 0 && nHi >= 1 && nLo >= 1 &&
                fpsHi < fpsLo * 1.05 && tempHi > tempLo + 4) {
                swprintf(b, 512,
                         T(L"Мощность впустую: при SPL %d Вт средний FPS %.0f, при %d Вт %.0f, а температура выше на %.0f°C. Прирост не стоит шума, верни %d Вт."),
                         splHi, fpsHi, splLo, fpsLo,
                         tempHi - tempLo, splLo);
                add(b);
            }
        }
        // 8) temperature drift over time, same SPL
        const SessSummary* newest = v[0];
        const SessSummary* oldest = v.back();
        double tNew = std::max(newest->cpuTempAvg, newest->gpuTempAvg);
        double tOld = std::max(oldest->cpuTempAvg, oldest->gpuTempAvg);
        long long spanDays = (newest->startUnix - oldest->startUnix) / 86400;
        if (tNew > 0 && tOld > 0 && spanDays >= 14 &&
            newest->spl == oldest->spl && newest->spl > 0 &&
            tNew > tOld + 5) {
            swprintf(b, 512,
                     T(L"Температура выросла со временем: средняя %.0f°C против %.0f°C %lld дн. назад при том же лимите %d Вт. Похоже на пыль или термопасту."),
                     tNew, tOld, spanDays, newest->spl);
            add(b);
        }
        // 9) trend: dips in most sessions
        int dipSessions = 0, fpsSessions = 0;
        for (auto s : v) if (s->below30 >= 0) {
            fpsSessions++;
            if (s->below30 >= 10) dipSessions++;
        }
        if (fpsSessions >= 3 && dipSessions * 2 >= fpsSessions) {
            double avgBelow = SessAvgOf(v, &SessSummary::below30, 5);
            swprintf(b, 512,
                     T(L"Просадки повторяются: в %d из %d сессий ниже 30 FPS было от 10%% времени, в среднем %.0f%%. Это не случайный бой, а закономерность настроек или сцены."),
                     dipSessions, fpsSessions, avgBelow);
            add(b);
        }
    }
    if (out.empty() || (n < 3 && out.find(L"•") == out.rfind(L"•"))) {
        if (n >= 3)
            add(T(L"Явных проблем по сессиям не видно: упоров в температуру, лимит и батарею правила не нашли."));
    }
    return out;
}
static std::wstring SessSummaryText(const SessSummary& s) {
    std::wstring out;
    wchar_t b[512];
    auto line = [&](const std::wstring& t) {
        if (!out.empty()) out += L"\n";
        out += t;
    };
    swprintf(b, 512, L"%s · %s", s.game.c_str(), s.date.c_str());
    line(b);
    swprintf(b, 512, T(L"Длительность: %d мин %d с"),
             s.durationSec / 60, s.durationSec % 60);
    line(b);
    if (s.fpsAvg >= 0) {
        swprintf(b, 512,
                 T(L"FPS средний %.0f, минимальный %.0f; ниже 30: %.0f%%, ниже 60: %.0f%%"),
                 s.fpsAvg, s.fpsMin, s.below30, s.below60);
        line(b);
        swprintf(b, 512, T(L"Frame time средний %.1f мс, разброс %.1f мс"),
                 s.ftAvg, s.ftStd);
        line(b);
    } else {
        line(T(L"FPS: нет данных (RTSS не отдавал кадры этой игры)"));
    }
    if (s.cpuTempAvg >= 0 || s.gpuTempAvg >= 0) {
        swprintf(b, 512,
                 T(L"Температура CPU %.0f/%.0f°C, GPU %.0f/%.0f°C (средняя/макс)"),
                 s.cpuTempAvg, s.cpuTempMax, s.gpuTempAvg, s.gpuTempMax);
        line(b);
    } else line(T(L"Температуры: нет данных"));
    if (s.powerAvg >= 0) {
        swprintf(b, 512, T(L"Мощность средняя %.1f Вт, кулер %.0f/%.0f об/мин"),
                 s.powerAvg, s.fanAvg, s.fanMax);
        line(b);
    }
    if (s.battStart >= 0 && s.battEnd >= 0) {
        swprintf(b, 512, T(L"Батарея %d%% → %d%%%s"),
                 s.battStart, s.battEnd,
                 s.acFrac >= 0.8 ? T(L" (от сети)") : L"");
        line(b);
    }
    swprintf(b, 512,
             T(L"Настройки: %s, лимиты %d/%d/%d Вт, EPP %d, лимит FPS %s, потоки %d"),
             ModeName(s.mode), s.spl, s.sppt, s.fppt, s.epp,
             s.fpsLimit > 0 ? std::to_wstring(s.fpsLimit).c_str()
                            : T(L"выкл"),
             s.threads);
    line(b);
    if (!s.compare.empty()) line(s.compare);
    return out;
}

// --- live recording state ---
struct SessLive {
    bool active = false;
    bool confirmed = false; // looks like a game
    std::wstring exe;
    DWORD pid = 0;
    time_t start = 0;
    int samples = 0;
    std::vector<std::array<double, 12>> rows; // per-second raw
    // fps, ft, cpuT, gpuT, cpuLoad, gpuLoad, power, fan, batt, ac, spl, tempMax
    int battStart = -1;
    long mode = -1;
    int spl = -1, sppt = -1, fppt = -1, epp = -1, fpsLimit = -1,
        threads = -1;
    int otherFgSec = 0;
    int noFrameSec = 0; // v2.4.4 frames stopped counter
    bool marked = false; // user-marked or profile-bound (label only)
    std::wstring otherExe;
};
static SessLive g_sess;
static void SessReadSettings(SessLive& s) {
    s.mode = GetMode();
    long mm = s.mode == 255 ? 0xFF : s.mode;
    if (mm == 1 || mm == 2 || mm == 3 || mm == 0xFF) {
        long spl = GetFeature(0x01020000 | ((unsigned long)mm << 8));
        long sppt = GetFeature(0x01010000 | ((unsigned long)mm << 8));
        long fppt = GetFeature(0x01030000 | ((unsigned long)mm << 8));
        if (spl > 0) s.spl = (int)spl;
        if (sppt > 0) s.sppt = (int)sppt;
        if (fppt > 0) s.fppt = (int)fppt;
    }
    DWORD epp = 0;
    if (ReadPowerSetting(GUID_PERFEPP, &epp) && epp <= 100)
        s.epp = (int)epp;
    int fl = RtssReadFpsLimit();
    if (fl >= 0) s.fpsLimit = fl;
    int th = ReadCpuThreads();
    if (th > 0) s.threads = th;
}
// v2.4.3 privacy filter: known non-games never become sessions,
// even if RTSS reports frames for them (browsers/messengers do).
static bool SessExeExcluded(const std::wstring& exe) {
    static const wchar_t* skip[] = {
        // browsers
        L"chrome.exe", L"msedge.exe", L"firefox.exe", L"opera.exe",
        L"brave.exe", L"vivaldi.exe", L"arc.exe", L"yandex.exe",
        L"msedgewebview2.exe",
        // messengers and chat
        L"telegram.exe", L"whatsapp.exe", L"discord.exe",
        L"signal.exe", L"viber.exe", L"skype.exe", L"teams.exe",
        L"ms-teams.exe", L"slack.exe", L"zoom.exe",
        // Muse and assistants
        L"muse.root.exe", L"muse.exe",
        // shell and system
        L"explorer.exe", L"dwm.exe", L"shellexperiencehost.exe",
        L"startmenuexperiencehost.exe", L"searchhost.exe",
        L"textinputhost.exe", L"applicationframehost.exe",
        L"systemsettings.exe", L"taskmgr.exe", L"csrss.exe",
        L"winlogon.exe", L"sihost.exe", L"runtimebroker.exe",
        L"ctfmon.exe", L"conhost.exe", L"cmd.exe", L"powershell.exe",
        L"windowsterminal.exe", L"notepad.exe", L"code.exe",
        L"hwinfo64.exe", L"librehardwaremonitor.exe", L"rtss.exe",
        L"legionspace.exe", L"steam.exe", L"steamwebhelper.exe",
        // AMD Adrenalin and driver service windows: they present
        // frames but are not games (RadeonSoftware.exe started a
        // session and held overlay FPS on the desktop, 2027-01-01)
        L"radeonsoftware.exe", L"cnext.exe", L"amdow.exe",
        L"amdrssserv.exe", L"atieclxx.exe", L"atiesrxx.exe",
        // Lossless Scaling presents upscaled frames but is not
        // the game (session started on it, 2027-01-01)
        L"losslessscaling.exe"};
    for (auto e : skip) if (exe == e) return true;
    if (exe == ExeBaseName(ExePath())) return true; // LunaControl itself
    if (SessInList(g_sessExcludes, exe)) return true; // user exclusion wins
    return false;
}
static void SessFinish(const char* why);
static void SessStart(const std::wstring& exe, DWORD pid, HWND fg) {
    g_sess = SessLive();
    g_sess.active = true;
    g_sess.exe = exe;
    g_sess.pid = pid;
    g_sess.start = time(nullptr);
    bool bound = false;
    for (auto& bd : g_autoBind) if (bd.exe == exe) bound = true;
    (void)fg;
    // v2.4.4: start happens only on RTSS FPS frames (caller
    // checked); marking/binding is a label, never the trigger.
    g_sess.confirmed = true;
    g_sess.marked = bound || SessInList(g_sessGames, exe);
    SessReadSettings(g_sess);
    SYSTEM_POWER_STATUS ps;
    if (GetSystemPowerStatus(&ps) && ps.BatteryLifePercent != 255)
        g_sess.battStart = ps.BatteryLifePercent;
    Log("session start on FPS frames exe=%s pid=%lu marked=%d mode=%ld limits=%d/%d/%d",
        ToUtf8(exe.c_str()).c_str(), pid, g_sess.marked ? 1 : 0,
        g_sess.mode, g_sess.spl, g_sess.sppt, g_sess.fppt);
    RefreshSessionsUi();
}
static std::string SessNum(double v, const char* fmt = "%.2f") {
    if (v < 0) return "na";
    char b[64]; snprintf(b, sizeof(b), fmt, v);
    return b;
}
static void SessSaveSummary(SessSummary& s,
                            const std::vector<std::array<double, 12>>& rows) {
    CreateDirectoryW(SessionsDir().c_str(), nullptr);
    struct tm tmv; localtime_s(&tmv, (time_t*)&s.startUnix);
    char stamp[32];
    strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tmv);
    std::string gameA = ToUtf8(s.game.c_str());
    for (auto& ch : gameA)
        if (!isalnum((unsigned char)ch) && ch != '.' && ch != '-')
            ch = '_';
    std::wstring base = L"session-" + SessWiden(stamp) + L"-" +
                        SessWiden(gameA);
    s.file = base + L".txt";
    // Comparison vs previous sessions of same game on other settings
    auto prev = SessOfGame(s.game);
    if (!prev.empty() && s.fpsAvg > 0) {
        double fSum = 0, tSum = 0, fanSum = 0;
        int nF = 0, nT = 0, nFan = 0;
        bool settingsDiffer = false;
        for (auto p : prev) {
            if (p->spl != s.spl || p->epp != s.epp ||
                p->fpsLimit != s.fpsLimit || p->threads != s.threads)
                settingsDiffer = true;
            if (p->fpsAvg > 0) { fSum += p->fpsAvg; nF++; }
            double t = std::max(p->cpuTempAvg, p->gpuTempAvg);
            if (t > 0) { tSum += t; nT++; }
            if (p->fanAvg > 0) { fanSum += p->fanAvg; nFan++; }
        }
        if (settingsDiffer && nF > 0) {
            wchar_t b[384];
            double tNow = std::max(s.cpuTempAvg, s.gpuTempAvg);
            swprintf(b, 384,
                     T(L"Сравнение: средний FPS %.0f против %.0f в прошлых %d сессиях на других настройках, температура %.0f°C против %.0f°C, кулер %.0f против %.0f об/мин"),
                     s.fpsAvg, fSum / nF, nF, tNow,
                     nT ? tSum / nT : -1, s.fanAvg,
                     nFan ? fanSum / nFan : -1);
            s.compare = b;
        }
    }
    std::wstring path = SessionsDir() + L"\\" + s.file;
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) {
        Log("session summary save failed err=%lu path=%s",
            GetLastError(), ToUtf8(path.c_str()).c_str());
        return;
    }
    auto kv = [&](const char* k, const std::string& v) {
        fprintf(f, "%s=%s\n", k, v.c_str());
    };
    fprintf(f, "# LunaControl session summary v2.3.0\n");
    kv("game", ToUtf8(s.game.c_str()));
    kv("date", ToUtf8(s.date.c_str()));
    kv("start_unix", std::to_string((long long)s.startUnix));
    kv("duration_sec", std::to_string(s.durationSec));
    kv("samples", std::to_string(s.samples));
    kv("fps_avg", SessNum(s.fpsAvg));
    kv("fps_min", SessNum(s.fpsMin));
    kv("below30_pct", SessNum(s.below30));
    kv("below60_pct", SessNum(s.below60));
    kv("ft_avg_ms", SessNum(s.ftAvg));
    kv("ft_std_ms", SessNum(s.ftStd));
    kv("fps_first_half", SessNum(s.fpsFirst));
    kv("fps_second_half", SessNum(s.fpsSecond));
    kv("cpu_temp_avg", SessNum(s.cpuTempAvg));
    kv("cpu_temp_max", SessNum(s.cpuTempMax));
    kv("gpu_temp_avg", SessNum(s.gpuTempAvg));
    kv("gpu_temp_max", SessNum(s.gpuTempMax));
    kv("cpu_load_avg", SessNum(s.cpuLoadAvg));
    kv("gpu_load_avg", SessNum(s.gpuLoadAvg));
    kv("power_avg_w", SessNum(s.powerAvg));
    kv("power_near_spl_frac", SessNum(s.powerNearSpl, "%.3f"));
    kv("fan_avg", SessNum(s.fanAvg, "%.0f"));
    kv("fan_max", SessNum(s.fanMax, "%.0f"));
    kv("batt_start", std::to_string(s.battStart));
    kv("batt_end", std::to_string(s.battEnd));
    kv("ac_frac", SessNum(s.acFrac, "%.3f"));
    kv("mode", std::to_string(s.mode));
    kv("spl", std::to_string(s.spl));
    kv("sppt", std::to_string(s.sppt));
    kv("fppt", std::to_string(s.fppt));
    kv("epp", std::to_string(s.epp));
    kv("fps_limit", std::to_string(s.fpsLimit));
    kv("threads", std::to_string(s.threads));
    if (!s.compare.empty()) kv("compare", ToUtf8(s.compare.c_str()));
    fclose(f);
    // Raw per-second CSV twin.
    std::wstring csvPath = SessionsDir() + L"\\" + base + L".csv";
    FILE* cf = _wfopen(csvPath.c_str(), L"wb");
    if (cf) {
        fprintf(cf, "sec,fps,ft_ms,cpu_temp,gpu_temp,cpu_load,gpu_load,power_w,fan_rpm,batt_pct,ac,spl_w\n");
        for (size_t i = 0; i < rows.size(); i++) {
            auto& r = rows[i];
            fprintf(cf, "%zu,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s\n", i,
                    SessNum(r[0], "%.1f").c_str(), SessNum(r[1], "%.2f").c_str(),
                    SessNum(r[2], "%.0f").c_str(), SessNum(r[3], "%.0f").c_str(),
                    SessNum(r[4], "%.0f").c_str(), SessNum(r[5], "%.0f").c_str(),
                    SessNum(r[6], "%.2f").c_str(), SessNum(r[7], "%.0f").c_str(),
                    SessNum(r[8], "%.0f").c_str(), SessNum(r[9], "%.0f").c_str(),
                    SessNum(r[10], "%.0f").c_str());
        }
        fclose(cf);
    }
    Log("session summary saved file=%s game=%s dur=%ds fps_avg=%s samples=%d",
        ToUtf8(s.file.c_str()).c_str(), ToUtf8(s.game.c_str()).c_str(),
        s.durationSec, SessNum(s.fpsAvg, "%.1f").c_str(), s.samples);
    SessCleanupOld();
}
static void SessFinish(const char* why) {
    if (!g_sess.active) return;
    SessLive s = g_sess;
    g_sess = SessLive();
    int dur = s.samples; // 1 sample = 1 s of foreground time
    Log("session finish exe=%s why=%s samples=%d confirmed=%d",
        ToUtf8(s.exe.c_str()).c_str(), why, dur,
        s.confirmed ? 1 : 0);
    if (!s.confirmed || dur < 60) {
        Log("session discarded (%s)", !s.confirmed
            ? "not confirmed as game" : "shorter than 60 s");
        RefreshSessionsUi();
        return;
    }
    SessSummary sum;
    sum.game = s.exe;
    sum.startUnix = (long long)s.start;
    struct tm tmv; localtime_s(&tmv, &s.start);
    wchar_t db[32];
    swprintf(db, 32, L"%04d-%02d-%02d %02d:%02d",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
             tmv.tm_hour, tmv.tm_min);
    sum.date = db;
    sum.durationSec = dur;
    sum.samples = s.samples;
    sum.mode = s.mode; sum.spl = s.spl; sum.sppt = s.sppt;
    sum.fppt = s.fppt; sum.epp = s.epp; sum.fpsLimit = s.fpsLimit;
    sum.threads = s.threads;
    sum.battStart = s.battStart;
    // Aggregates; -1 in a row = no data, never counted as zero.
    auto agg = [&](int col, double& avg, double& mx) {
        double total = 0; int n = 0; mx = -1;
        for (auto& r : s.rows) if (r[col] >= 0) {
            total += r[col]; n++;
            if (r[col] > mx) mx = r[col];
        }
        avg = n ? total / n : -1;
        if (!n) mx = -1;
    };
    double mx;
    agg(0, sum.fpsAvg, mx);
    if (sum.fpsAvg >= 0) {
        double mn = 1e9; int b30 = 0, b60 = 0, n = 0;
        double f1 = 0, f2 = 0; int n1 = 0, n2 = 0;
        for (size_t i = 0; i < s.rows.size(); i++) {
            double fps = s.rows[i][0];
            if (fps < 0) continue;
            n++; if (fps < mn) mn = fps;
            if (fps < 30) b30++;
            if (fps < 60) b60++;
            if (i < s.rows.size() / 2) { f1 += fps; n1++; }
            else { f2 += fps; n2++; }
        }
        sum.fpsMin = mn;
        sum.below30 = n ? b30 * 100.0 / n : -1;
        sum.below60 = n ? b60 * 100.0 / n : -1;
        sum.fpsFirst = n1 ? f1 / n1 : -1;
        sum.fpsSecond = n2 ? f2 / n2 : -1;
    }
    agg(1, sum.ftAvg, mx);
    if (sum.ftAvg >= 0) {
        double var = 0; int n = 0;
        for (auto& r : s.rows) if (r[1] >= 0) {
            var += (r[1] - sum.ftAvg) * (r[1] - sum.ftAvg); n++;
        }
        sum.ftStd = n ? sqrt(var / n) : -1;
    }
    agg(2, sum.cpuTempAvg, sum.cpuTempMax);
    agg(3, sum.gpuTempAvg, sum.gpuTempMax);
    agg(4, sum.cpuLoadAvg, mx);
    agg(5, sum.gpuLoadAvg, mx);
    agg(6, sum.powerAvg, mx);
    agg(7, sum.fanAvg, sum.fanMax);
    {
        int nearCnt = 0, n = 0, acN = 0, acTotal = 0;
        for (auto& r : s.rows) {
            if (r[6] >= 0 && r[10] > 0) {
                n++;
                if (r[6] >= r[10] * 0.95) nearCnt++;
            }
            if (r[9] >= 0) { acTotal++; if (r[9] > 0) acN++; }
            if (r[8] >= 0) sum.battEnd = (int)r[8];
        }
        sum.powerNearSpl = n ? (double)nearCnt / n : -1;
        sum.acFrac = acTotal ? (double)acN / acTotal : -1;
    }
    SessSaveSummary(sum, s.rows);
    SessLoadList();
    g_sessSel = 0;
    RefreshSessionsUi();
    std::wstring rec = SessRecommendations(sum.game);
    Log("session recommendations for %s: %s",
        ToUtf8(sum.game.c_str()).c_str(),
        ToUtf8(rec.c_str()).c_str());
    wchar_t b[256];
    if (sum.fpsAvg >= 0)
        swprintf(b, 256, T(L"Сессия %s сохранена: %d мин, средний FPS %.0f"),
                 sum.game.c_str(), sum.durationSec / 60, sum.fpsAvg);
    else
        swprintf(b, 256, T(L"Сессия %s сохранена: %d мин, FPS нет данных"),
                 sum.game.c_str(), sum.durationSec / 60);
    SetStatus(b);
}
static void SessSample(double fpsIn = -1, double ftIn = -1) {
    OvCfg all = OvCfgCopy(); // built-in sensors (v2.5.8)
    for (int i = 0; i < OVB_COUNT; i++) all.blocks[i] = true;
    OvMetrics m;
    AcquireSRWLockExclusive(&g_ovCollectLock);
    m = OvCollect(all);
    ReleaseSRWLockExclusive(&g_ovCollectLock);
    // Firmware fallbacks when a sensor is absent.
    if (m.cpuTemp < 0) {
        long t = GetFeature(ID_CPU_TEMP);
        if (t > 0 && t < 130) m.cpuTemp = (double)t;
    }
    if (m.gpuTemp < 0) {
        long t = GetFeature(ID_GPU_TEMP);
        if (t > 0 && t < 130) m.gpuTemp = (double)t;
    }
    if (m.fan < 0) {
        long rpm = GetFeature(ID_FAN_RPM);
        if (rpm >= 0) m.fan = (double)rpm;
    }
    if (fpsIn > 0) { m.fps = fpsIn; m.frametime = ftIn; } // exact pid frames
    SYSTEM_POWER_STATUS ps;
    double batt = -1, ac = -1;
    if (GetSystemPowerStatus(&ps)) {
        if (ps.BatteryLifePercent != 255) batt = ps.BatteryLifePercent;
        if (ps.ACLineStatus != 255) ac = ps.ACLineStatus == 1 ? 1 : 0;
    }
    if (g_sess.samples % 10 == 0) SessReadSettings(g_sess);
    std::array<double, 12> row = {
        m.fps, m.frametime, m.cpuTemp, m.gpuTemp, m.cpuLoad,
        m.gpuLoad, m.cpuPower, m.fan, batt, ac,
        g_sess.spl > 0 ? (double)g_sess.spl : -1,
        std::max(m.cpuTemp, m.gpuTemp)};
    g_sess.rows.push_back(row);
    g_sess.samples++;
}
static void SessionTick() {
    if (!g_sessEnabled) {
        if (g_sess.active) SessFinish("recording disabled");
        return;
    }
    HWND fg = GetForegroundWindow();
    bool panelFg = !fg || fg == g_hwnd || IsChild(g_hwnd, fg);
    DWORD fgPid = 0;
    std::wstring fgExe;
    if (!panelFg) fgExe = WindowExeName(fg, &fgPid);
    if (g_sess.active) {
        if (!ProcessAlive(g_sess.pid, g_sess.exe)) {
            SessFinish("game exited");
            return;
        }
        if (SessInList(g_sessExcludes, g_sess.exe)) {
            SessFinish("excluded by user");
            return;
        }
        // A different foreground program with its own FPS frames
        // takes over: finish this session, start the next on frames.
        if (!panelFg && fgPid && fgExe != g_sess.exe &&
            !AutoExeExcluded(fgExe) && !SessExeExcluded(fgExe)) {
            double f2, ft2;
            if (FramesForPid(fgPid, &f2, &ft2)) {
                if (fgExe == g_sess.otherExe) g_sess.otherFgSec++;
                else { g_sess.otherExe = fgExe; g_sess.otherFgSec = 1; }
                if (g_sess.otherFgSec >= 3) {
                    SessFinish("game changed (FPS frames)");
                    SessStart(fgExe, fgPid, fg);
                    SessSample(f2, ft2);
                    return;
                }
            } else { g_sess.otherFgSec = 0; g_sess.otherExe.clear(); }
        }
        double fps, ft;
        bool frames = FramesForPid(g_sess.pid, &fps, &ft);
        if (frames) {
            g_sess.noFrameSec = 0;
            // Sample only while the game is foreground (panel and
            // Alt-Tab pause sampling, session itself stays alive
            // as long as frames keep coming).
            if (!panelFg && fgExe == g_sess.exe && fgPid == g_sess.pid) {
                SessSample(fps, ft);
                if (g_sess.samples % 10 == 0 && IsWindowVisible(g_hwnd))
                    RefreshSessionsUi();
            }
        } else {
            // Frames stopped: short grace for loading screens,
            // then the session ends exactly on the FPS counter.
            if (++g_sess.noFrameSec >= 5) {
                Log("session FPS frames stopped exe=%s grace=%ds",
                    ToUtf8(g_sess.exe.c_str()).c_str(), g_sess.noFrameSec);
                SessFinish("FPS frames stopped");
            }
        }
        return;
    }
    // No session: start only when the foreground program itself
    // produces RTSS FPS frames. Marking/binding alone never starts.
    if (panelFg || !fgPid || AutoExeExcluded(fgExe)) return;
    if (SessExeExcluded(fgExe)) {
        static std::wstring lastRejected;
        if (fgExe != lastRejected) {
            lastRejected = fgExe;
            Log("session candidate rejected exe=%s why=excluded (privacy filter)",
                ToUtf8(fgExe.c_str()).c_str());
        }
        return;
    }
    double fps, ft;
    if (FramesForPid(fgPid, &fps, &ft)) {
        SessStart(fgExe, fgPid, fg);
        SessSample(fps, ft);
    }
}
static void SessSetEnabled(bool on) {
    g_sessEnabled = on;
    std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
    WritePrivateProfileStringW(L"sessions", L"enabled",
                               on ? L"1" : L"0", ini.c_str());
    Log("sessions recording enabled=%d", on ? 1 : 0);
    if (!on && g_sess.active) SessFinish("recording disabled");
    RefreshSessionsUi();
    SetStatus(on ? T(L"Запись сессий включена")
                 : T(L"Запись сессий выключена"));
}
static void SessLoadConfig() {
    std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
    g_sessEnabled = GetPrivateProfileIntW(L"sessions", L"enabled", 0, // v2.4.7 fresh default off
                                          ini.c_str()) != 0;
    g_sessGames = SessParseList(L"games");
    g_sessExcludes = SessParseList(L"excludes");
    Log("sessions config enabled=%d games=%d excludes=%d",
        g_sessEnabled ? 1 : 0, (int)g_sessGames.size(),
        (int)g_sessExcludes.size());
    SessLoadList();
}
static void SessRefreshListsUi();
static void RefreshSessionsUi() {
    if (g_hSessEnable)
        SendMessageW(g_hSessEnable, BM_SETCHECK,
                     g_sessEnabled ? BST_CHECKED : BST_UNCHECKED, 0);
    if (g_hSessStatus) {
        std::wstring t;
        if (!g_sessEnabled) t = T(L"Запись выключена");
        else if (g_sess.active && g_sess.confirmed) {
            wchar_t b[256];
            swprintf(b, 256, T(L"Идёт запись: %s, %d мин %d с"),
                     g_sess.exe.c_str(), g_sess.samples / 60,
                     g_sess.samples % 60);
            t = b;
        } else t = T(L"Запись ждёт кадры FPS");
        SetWindowTextW(g_hSessStatus, t.c_str());
        InvalidateRect(g_hSessStatus, nullptr, TRUE);
    }
    if (g_hSessList) {
        std::wstring t;
        if (g_sessList.empty())
            t = T(L"Сессий пока нет");
        for (size_t i = 0; i < g_sessList.size() && i < 5; i++) {
            auto& s = g_sessList[i];
            wchar_t b[256];
            if (s.fpsAvg >= 0)
                swprintf(b, 256, L"%s%s · %s · %d %s · FPS %.0f",
                         (int)i == g_sessSel ? L"▶ " : L"  ",
                         s.game.c_str(), s.date.c_str(),
                         s.durationSec / 60, T(L"мин"), s.fpsAvg);
            else
                swprintf(b, 256, L"%s%s · %s · %d %s · FPS --",
                         (int)i == g_sessSel ? L"▶ " : L"  ",
                         s.game.c_str(), s.date.c_str(),
                         s.durationSec / 60, T(L"мин"));
            if (!t.empty()) t += L"\n";
            t += b;
        }
        SetWindowTextW(g_hSessList, t.c_str());
        InvalidateRect(g_hSessList, nullptr, TRUE);
    }
    if (g_hSessSelVal) {
        wchar_t b[64];
        if (g_sessList.empty())
            swprintf(b, 64, T(L"Сессия 0 из 0"));
        else
            swprintf(b, 64, T(L"Сессия %d из %d"), g_sessSel + 1,
                     (int)g_sessList.size());
        SetWindowTextW(g_hSessSelVal, b);
        InvalidateRect(g_hSessSelVal, nullptr, TRUE);
    }
    if (g_hSessSummary) {
        std::wstring t = g_sessList.empty()
            ? std::wstring(T(L"Сводка появится после первой сессии от 60 секунд."))
            : SessSummaryText(g_sessList[g_sessSel]);
        SetWindowTextW(g_hSessSummary, t.c_str());
        InvalidateRect(g_hSessSummary, nullptr, TRUE);
    }
    if (g_hSessRec) {
        std::wstring game = g_sessList.empty() ? L""
                            : g_sessList[g_sessSel].game;
        SetWindowTextW(g_hSessRec, SessRecommendations(game).c_str());
        InvalidateRect(g_hSessRec, nullptr, TRUE);
    }
    SessRefreshListsUi();
    // v2.4.4: section height follows content; relayout only
    // when the fitted height actually changes.
    {
        // v2.9.0 fix: relayout when the actual text changes,
        // not only its length (same-length text can wrap
        // differently), and when panel width/language change.
        static unsigned lastHash = 0;
        unsigned hash = 2166136261u;
        auto mixText = [&](HWND h) {
            if (!h) return;
            int n = GetWindowTextLengthW(h);
            std::wstring t(n + 1, L'\0');
            if (n) GetWindowTextW(h, &t[0], n + 1);
            for (wchar_t ch : t) { hash ^= (unsigned)ch; hash *= 16777619u; }
        };
        mixText(g_hSessList); mixText(g_hSessSummary); mixText(g_hSessRec);
        hash ^= (unsigned)(g_panelWidth * 4 + g_lang);
        if (hash != lastHash) { lastHash = hash; ApplyAppearanceLayout(); }
    }
}
static void SessRefreshListsUi() {
    if (g_sessGameSel >= (int)g_sessGames.size())
        g_sessGameSel = g_sessGames.empty() ? 0 : (int)g_sessGames.size() - 1;
    if (g_sessExclSel >= (int)g_sessExcludes.size())
        g_sessExclSel = g_sessExcludes.empty() ? 0 : (int)g_sessExcludes.size() - 1;
    if (g_hSessGameVal) {
        std::wstring t = std::wstring(T(L"Назначенные игры")) + L": " +
            (g_sessGames.empty() ? std::wstring(T(L"нет"))
                                 : g_sessGames[g_sessGameSel]);
        SetWindowTextW(g_hSessGameVal, t.c_str());
        InvalidateRect(g_hSessGameVal, nullptr, TRUE);
    }
    if (g_hSessExclVal) {
        std::wstring t = std::wstring(T(L"Исключения")) + L": " +
            (g_sessExcludes.empty() ? std::wstring(T(L"нет"))
                                    : g_sessExcludes[g_sessExclSel]);
        SetWindowTextW(g_hSessExclVal, t.c_str());
        InvalidateRect(g_hSessExclVal, nullptr, TRUE);
    }
}
static std::wstring SessCurrentExe() {
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    std::wstring exe;
    if (fg && fg != g_hwnd && !IsChild(g_hwnd, fg))
        exe = WindowExeName(fg, &pid);
    if ((exe.empty() || AutoExeExcluded(exe)) && g_lastFg)
        exe = WindowExeName(g_lastFg, &pid);
    if (AutoExeExcluded(exe)) exe.clear();
    return exe;
}
static void SessMarkCurrent(bool exclude) {
    std::wstring exe = SessCurrentExe();
    if (exe.empty()) {
        SetStatus(T(L"Не удалось определить текущую программу"));
        Log("session mark failed: no current program");
        return;
    }
    auto& mine = exclude ? g_sessExcludes : g_sessGames;
    auto& other = exclude ? g_sessGames : g_sessExcludes;
    other.erase(std::remove(other.begin(), other.end(), exe), other.end());
    if (!SessInList(mine, exe)) mine.push_back(exe);
    if (exclude) g_sessExclSel = (int)g_sessExcludes.size() - 1;
    else g_sessGameSel = (int)g_sessGames.size() - 1;
    SessSaveLists();
    Log("session %s exe=%s", exclude ? "excluded by user" : "marked as game",
        ToUtf8(exe.c_str()).c_str());
    wchar_t b[256];
    swprintf(b, 256, exclude ? T(L"Программа исключена: %s")
                             : T(L"Игра назначена: %s. Запись начнётся по кадрам FPS"),
             exe.c_str());
    SetStatus(b);
    if (exclude && g_sess.active && g_sess.exe == exe)
        SessFinish("excluded by user");
    RefreshSessionsUi();
}
static void SessRemoveFromList(bool exclude) {
    auto& v = exclude ? g_sessExcludes : g_sessGames;
    int& sel = exclude ? g_sessExclSel : g_sessGameSel;
    if (v.empty()) return;
    if (sel >= (int)v.size()) sel = (int)v.size() - 1;
    std::wstring exe = v[sel];
    v.erase(v.begin() + sel);
    if (sel >= (int)v.size() && sel > 0) sel--;
    SessSaveLists();
    Log("session list remove %s exe=%s",
        exclude ? "excludes" : "games", ToUtf8(exe.c_str()).c_str());
    wchar_t b[256];
    swprintf(b, 256, T(L"Убрано из списка: %s"), exe.c_str());
    SetStatus(b);
    RefreshSessionsUi();
}
static void SessOpenFolder() {
    CreateDirectoryW(SessionsDir().c_str(), nullptr);
    ShellExecuteW(nullptr, L"open", SessionsDir().c_str(), nullptr,
                  nullptr, SW_SHOWNORMAL);
    Log("sessions folder opened %s",
        ToUtf8(SessionsDir().c_str()).c_str());
}
static void SessDeleteAll() {
    if (MessageBoxW(g_hwnd,
            T(L"Удалить все записанные сессии? Файлы сводок и CSV в папке Sessions будут удалены."),
            L"LunaControl", MB_YESNO | MB_ICONQUESTION) != IDYES)
        return;
    int removed = 0;
    for (const wchar_t* pat : {L"\\session-*.txt", L"\\session-*.csv"}) {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((SessionsDir() + pat).c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                DeleteFileW((SessionsDir() + L"\\" + fd.cFileName).c_str()))
                removed++;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    Log("sessions deleted by user files=%d", removed);
    SessLoadList();
    RefreshSessionsUi();
    SetStatus(T(L"Все сессии удалены"));
}
static void SessShutdown() {
    if (g_sess.active) SessFinish("program exit");
}


// v1.6: «Сохранить настройки» — full snapshot to
// lunacontrol-saved.ini [saved] plus explicit flush of the
// ini-backed settings (overlay/appearance/language/gamepad).
// On startup the snapshot is applied again (RestoreSavedSettings)
// so everything stays as it was when the user saved.
static void OvSaveConfig(); // defined with overlay below
static void AppearanceSaveIni();
static void SaveSettings() {
    Profile pr = CaptureCurrentProfile("save settings");
    WriteProfileIni(SavedIniPath(), "saved", pr);
    OvSaveConfig();
    AppearanceSaveIni();
    WarmSaveIni(); // v2.0.1
    {
        std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
        WritePrivateProfileStringW(L"ui", L"lang",
                                   g_lang ? L"en" : L"ru", ini.c_str());
    }
    GpSaveIni(); RemapSaveIni();
    IniSetInt("legion", "l", g_gp.legion[0]);
    IniSetInt("legion", "r", g_gp.legion[1]);
    IniSetInt("legion", "l_long", g_gp.legionLong[0]);
    IniSetInt("legion", "r_long", g_gp.legionLong[1]);
    Log("saved settings written to %s",
        ToUtf8(SavedIniPath().c_str()).c_str());
    SetStatus(T(L"Настройки сохранены — восстановятся при следующем запуске"));
}
static void RestoreSavedSettings() {
    Profile pr = ReadProfileIni(SavedIniPath(), "saved");
    if (!pr.filled) {
        Log("saved settings: none, skip restore");
        return;
    }
    Log("saved settings found, applying on startup");
    if (!g_startupVibration) g_suppressVibApply = true;
    ApplyProfileData(pr, T(L"Сохранённые настройки"));
    g_suppressVibApply = false;
    Log("saved settings applied");
}
static void BackupSettings() {
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t folder[64];
    swprintf(folder, 64, L"backup-%04d%02d%02d-%02d%02d%02d",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    std::wstring dir = ExeDir() + L"\\" + folder;
    BOOL made = CreateDirectoryW(dir.c_str(), nullptr);
    DWORD dirErr = made ? 0 : GetLastError();
    std::wstring srcIni = ExeDir() + L"\\lunacontrol.ini";
    std::wstring dstIni = dir + L"\\lunacontrol.ini";
    BOOL c1 = CopyFileW(srcIni.c_str(), dstIni.c_str(), FALSE);
    DWORD e1 = c1 ? 0 : GetLastError();
    std::wstring srcProf = ProfilesIniPath();
    std::wstring dstProf = dir + L"\\lunacontrol-profiles.ini";
    BOOL c2 = CopyFileW(srcProf.c_str(), dstProf.c_str(), FALSE);
    DWORD e2 = c2 ? 0 : GetLastError();
    Log("backup settings dir=%s made=%d err=%lu ini copied=%d err=%lu "
        "profiles copied=%d err=%lu",
        ToUtf8(dir.c_str()).c_str(), made ? 1 : 0, dirErr,
        c1 ? 1 : 0, e1, c2 ? 1 : 0, e2);
    wchar_t b[256];
    if (c1 || c2)
        swprintf(b, 256, T(L"Резервная копия: папка %s рядом с exe"), folder);
    else
        swprintf(b, 256, T(L"Резервная копия не удалась — см. лог"));
    SetStatus(b);
}


// ---------- v2.1.0: tray, export/import, update check ----------
static void ApplyLanguage(int lang, bool save); // defined below
static const char* LC_VERSION = "2.11.0";
static std::wstring g_updateTag, g_updateUrl;
static std::wstring g_updateName, g_updateBody; // v2.9.0 what's new
static std::wstring g_savedChangelogTag, g_savedChangelogName,
                    g_savedChangelogBody; // v2.9.0 what's new
static bool g_whatsNewPending = false; // v2.9.0 first launch after update
static HWND g_hWhatsNew = nullptr, g_hWhatsNewText = nullptr,
            g_hWhatsNewTitle = nullptr, g_hWhatsNewClose = nullptr;
static bool g_whatsNewShowingSaved = false;
static std::wstring g_updateAssetName, g_updateAssetUrl;
static std::string g_updateAssetDigest; // lowercase sha256 hex
static unsigned long long g_updateAssetSize = 0;
static volatile LONG g_updateBusy = 0;
static volatile LONG g_updateDownloadBusy = 0;
static bool g_updateDownloadPending = false;
static bool g_updateManual = false;
static std::wstring g_updateVerifyToken;

static bool ReadFileBytes(const std::wstring& path, std::string& out) {
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    char buf[8192]; size_t n;
    out.clear();
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    fclose(f);
    return true;
}
static bool WriteFileBytes(const std::wstring& path, const std::string& data) {
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return false;
    bool ok = data.empty() || fwrite(data.data(), 1, data.size(), f) == data.size();
    fclose(f);
    return ok;
}
// One-file bundle: header + per-file marker with byte size, raw bytes.
static void ExportSettings() {
    SaveSettings(); // flush current state into the ini files first
    wchar_t file[MAX_PATH] = L"lunacontrol-settings.lunacontrol";
    OPENFILENAMEW ofn{}; ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_hwnd; ofn.lpstrFile = file; ofn.nMaxFile = MAX_PATH;
    ofn.lpstrFilter = L"LunaControl settings (*.lunacontrol)\0*.lunacontrol\0All files\0*.*\0";
    ofn.lpstrDefExt = L"lunacontrol";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    if (!GetSaveFileNameW(&ofn)) { Log("export settings cancelled"); return; }
    const wchar_t* names[3] = {L"lunacontrol.ini",
                               L"lunacontrol-profiles.ini",
                               L"lunacontrol-saved.ini"};
    std::string bundle = "LUNACONTROL-EXPORT 1\n";
    int included = 0;
    for (auto name : names) {
        std::string data;
        if (!ReadFileBytes(ExeDir() + L"\\" + name, data)) continue;
        char hdr[128];
        snprintf(hdr, sizeof(hdr), "===FILE %ls %zu\n", name, data.size());
        bundle += hdr; bundle += data; bundle += "\n";
        included++;
    }
    bool ok = included > 0 && WriteFileBytes(file, bundle);
    Log("export settings -> %s files=%d bytes=%zu ok=%d",
        ToUtf8(file).c_str(), included, bundle.size(), ok ? 1 : 0);
    SetStatus(ok ? T(L"Настройки экспортированы в один файл")
                 : T(L"Экспорт настроек не удался — см. лог"));
}
static void ImportSettings() {
    wchar_t file[MAX_PATH] = L"";
    OPENFILENAMEW ofn{}; ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_hwnd; ofn.lpstrFile = file; ofn.nMaxFile = MAX_PATH;
    ofn.lpstrFilter = L"LunaControl settings (*.lunacontrol)\0*.lunacontrol\0All files\0*.*\0";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (!GetOpenFileNameW(&ofn)) { Log("import settings cancelled"); return; }
    std::string bundle;
    const std::string magic = "LUNACONTROL-EXPORT 1\n";
    if (!ReadFileBytes(file, bundle) ||
        bundle.compare(0, magic.size(), magic) != 0) {
        Log("import settings: bad file %s", ToUtf8(file).c_str());
        SetStatus(T(L"Импорт настроек не удался — см. лог"));
        return;
    }
    // Parse fully before touching anything (whitelisted names only).
    struct Part { std::wstring name; std::string data; };
    std::vector<Part> parts;
    size_t pos = magic.size();
    bool parseOk = true;
    while (pos < bundle.size()) {
        size_t eol = bundle.find('\n', pos);
        if (eol == std::string::npos) { parseOk = false; break; }
        std::string hdr = bundle.substr(pos, eol - pos);
        char name[64] = {}; unsigned long long sz = 0;
        if (sscanf(hdr.c_str(), "===FILE %63s %llu", name, &sz) != 2) {
            parseOk = false; break;
        }
        std::wstring wname(name, name + strlen(name));
        if (wname != L"lunacontrol.ini" &&
            wname != L"lunacontrol-profiles.ini" &&
            wname != L"lunacontrol-saved.ini") { parseOk = false; break; }
        size_t start = eol + 1;
        if (start + sz > bundle.size()) { parseOk = false; break; }
        parts.push_back({wname, bundle.substr(start, (size_t)sz)});
        pos = start + (size_t)sz;
        if (pos < bundle.size() && bundle[pos] == '\n') pos++;
    }
    if (!parseOk || parts.empty()) {
        Log("import settings: parse failed parts=%zu", parts.size());
        SetStatus(T(L"Импорт настроек не удался — см. лог"));
        return;
    }
    BackupSettings(); // recoverable: timestamped backup folder
    int written = 0;
    for (auto& part : parts)
        if (WriteFileBytes(ExeDir() + L"\\" + part.name, part.data)) written++;
    Log("import settings <- %s parts=%zu written=%d",
        ToUtf8(file).c_str(), parts.size(), written);
    if (!written) {
        SetStatus(T(L"Импорт настроек не удался — см. лог"));
        return;
    }
    // Apply: language, profiles, auto-profile, saved snapshot, UI.
    {
        wchar_t lb[16] = {};
        std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
        GetPrivateProfileStringW(L"ui", L"lang", L"en", lb, 16, ini.c_str());
        ApplyLanguage(wcscmp(lb, L"ru") == 0 ? 0 : 1, false);
    }
    LoadProfiles(); RefreshProfilesSection();
    LoadAutoProfile(); RefreshAutoProfileUi();
    GpLoadIni(); // imported ini values
    GpApplySavedSleep("import", true); // imported sleep, apply now
    StickCursorLoadIni(); // v2.6.3
    TilesLoadIni(); TilesRefresh(); ApplyAppearanceLayout(); // v2.4.8
    RestoreSavedSettings();
    RefreshAllPanelUi("import settings");
    SetStatus(T(L"Настройки импортированы и применены"));
}

// Update check + download via GitHub Releases API. Repo from
// lunacontrol.ini [update] repo=owner/name; default
// XENRIC-405/LunaControl (v2.1.3). Since v2.6.9 the release
// zip can be downloaded and installed from the panel; the
// release page button stays as the manual choice.
static void ParseSemver(const std::string& v, int out[3]) {
    out[0] = out[1] = out[2] = 0;
    const char* p = v.c_str();
    while (*p && !isdigit((unsigned char)*p)) p++;
    sscanf(p, "%d.%d.%d", &out[0], &out[1], &out[2]);
}
static bool VersionNewer(const std::string& tag) {
    int a[3], b[3];
    ParseSemver(tag, a); ParseSemver(LC_VERSION, b);
    for (int i = 0; i < 3; i++)
        if (a[i] != b[i]) return a[i] > b[i];
    return false;
}
static void AppendUtf8(std::string& out, unsigned cp) {
    if (cp < 0x80) out += (char)cp;
    else if (cp < 0x800) {
        out += (char)(0xC0 | (cp >> 6));
        out += (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += (char)(0xE0 | (cp >> 12));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    } else {
        out += (char)(0xF0 | (cp >> 18));
        out += (char)(0x80 | ((cp >> 12) & 0x3F));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    }
}
static bool JsonHex4(const std::string& js, size_t pos, unsigned& cp) {
    if (pos + 4 > js.size()) return false;
    cp = 0;
    for (int i = 0; i < 4; i++) {
        char c = js[pos + i]; cp <<= 4;
        if (c >= '0' && c <= '9') cp |= (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') cp |= (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') cp |= (unsigned)(c - 'A' + 10);
        else return false;
    }
    return true;
}
static std::string JsonString(const std::string& js, const char* key) {
    std::string pat = std::string("\"") + key + "\"";
    size_t k = js.find(pat);
    if (k == std::string::npos) return "";
    size_t colon = js.find(':', k + pat.size());
    if (colon == std::string::npos) return "";
    size_t q1 = js.find('"', colon);
    if (q1 == std::string::npos) return "";
    std::string out;
    for (size_t i = q1 + 1; i < js.size(); i++) {
        char c = js[i];
        if (c == '"') return out;
        if (c != '\\') { out += c; continue; }
        if (++i >= js.size()) break;
        switch (js[i]) {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'u': {
                unsigned cp = 0;
                if (!JsonHex4(js, i + 1, cp)) return out;
                i += 4;
                if (cp >= 0xD800 && cp <= 0xDBFF &&
                    i + 6 < js.size() && js[i + 1] == '\\' &&
                    js[i + 2] == 'u') {
                    unsigned lo = 0;
                    if (JsonHex4(js, i + 3, lo) &&
                        lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) +
                             (lo - 0xDC00);
                        i += 6;
                    }
                }
                AppendUtf8(out, cp);
                break;
            }
            default: out += js[i]; break;
        }
    }
    return "";
}
static std::wstring WideFromUtf8(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(),
                                nullptr, 0);
    if (n <= 0) return L"";
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}
static std::string LowerAscii(std::string s) {
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}
static unsigned long long JsonNumber(const std::string& js,
                                     const char* key) {
    std::string pat = std::string("\"") + key + "\"";
    size_t k = js.find(pat);
    if (k == std::string::npos) return 0;
    size_t colon = js.find(':', k + pat.size());
    if (colon == std::string::npos) return 0;
    const char* p = js.c_str() + colon + 1;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    char* end = nullptr;
    unsigned long long v = strtoull(p, &end, 10);
    return end == p ? 0 : v;
}
// v2.6.9: pick the release asset in the same GitHub API reply.
// Exact LunaControl-v<tag>.zip wins; any LunaControl-*.zip with a
// sha256 digest is the fallback. Name, size, digest and the
// browser_download_url are all required before a download starts.
static bool ParseReleaseAsset(const std::string& body,
                              const std::string& tag) {
    g_updateAssetName.clear(); g_updateAssetUrl.clear();
    g_updateAssetDigest.clear(); g_updateAssetSize = 0;
    size_t assets = body.find("\"assets\"");
    if (assets == std::string::npos) {
        Log("update asset: no assets array in release reply");
        return false;
    }
    size_t pos = body.find('[', assets);
    if (pos == std::string::npos) return false;
    std::string ver = tag;
    if (!ver.empty() && (ver[0] == 'v' || ver[0] == 'V'))
        ver.erase(ver.begin());
    std::string exact = LowerAscii("LunaControl-v" + ver + ".zip");
    struct Cand { std::string name, url, digest;
                  unsigned long long size = 0; int score = 0; };
    Cand best; int seen = 0;
    while (true) {
        size_t open = body.find('{', pos);
        size_t closeArr = body.find(']', pos);
        if (open == std::string::npos ||
            (closeArr != std::string::npos && closeArr < open))
            break;
        int depth = 0; bool inStr = false, esc = false;
        size_t end = open;
        for (; end < body.size(); end++) {
            char c = body[end];
            if (esc) { esc = false; continue; }
            if (c == '\\' && inStr) { esc = true; continue; }
            if (c == '"') inStr = !inStr;
            else if (!inStr && c == '{') depth++;
            else if (!inStr && c == '}' && --depth == 0) break;
        }
        if (end >= body.size()) break;
        std::string obj = body.substr(open, end - open + 1);
        pos = end + 1;
        Cand c;
        c.name = JsonString(obj, "name");
        c.url = JsonString(obj, "browser_download_url");
        c.digest = LowerAscii(JsonString(obj, "digest"));
        c.size = JsonNumber(obj, "size");
        if (c.digest.rfind("sha256:", 0) == 0)
            c.digest.erase(0, 7);
        seen++;
        std::string lname = LowerAscii(c.name);
        bool zip = lname.size() > 4 &&
            lname.compare(lname.size() - 4, 4, ".zip") == 0;
        bool plainName = c.name.find('/') == std::string::npos &&
                         c.name.find('\\') == std::string::npos;
        bool digestOk = c.digest.size() == 64 &&
            c.digest.find_first_not_of("0123456789abcdef") ==
                std::string::npos;
        bool urlOk = c.url.rfind("https://github.com/", 0) == 0;
        if (!zip || !plainName || !digestOk || !urlOk || c.size == 0) {
            Log("update asset skip name=%s size=%llu digestOk=%d urlOk=%d",
                c.name.c_str(), c.size, digestOk ? 1 : 0, urlOk ? 1 : 0);
            continue;
        }
        c.score = lname == exact ? 3
            : lname.rfind("lunacontrol-", 0) == 0 ? 2 : 1;
        if (c.score > best.score) best = c;
    }
    if (best.score == 0) {
        Log("update asset: none usable, assets seen=%d tag=%s",
            seen, tag.c_str());
        return false;
    }
    g_updateAssetName = WideFromUtf8(best.name);
    g_updateAssetUrl = WideFromUtf8(best.url);
    g_updateAssetDigest = best.digest;
    g_updateAssetSize = best.size;
    Log("update asset selected name=%s size=%llu sha256=%s assets=%d",
        best.name.c_str(), best.size, best.digest.c_str(), seen);
    return true;
}
static DWORD HttpStatusCode(HINTERNET req) {
    DWORD code = 0, len = sizeof(code);
    if (HttpQueryInfoW(req, HTTP_QUERY_STATUS_CODE |
                       HTTP_QUERY_FLAG_NUMBER, &code, &len, nullptr))
        return code;
    return 0;
}
static unsigned long long FileSize64(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad))
        return 0;
    return ((unsigned long long)fad.nFileSizeHigh << 32) |
           fad.nFileSizeLow;
}
// SHA-256 through BCrypt, loaded dynamically so the build command
// and link line stay unchanged.
static bool Sha256File(const std::wstring& path, std::string& hexOut) {
    typedef LONG (WINAPI* OpenAlgFn)(void**, const wchar_t*,
                                     const wchar_t*, ULONG);
    typedef LONG (WINAPI* CreateHashFn)(void*, void**, unsigned char*,
                                        ULONG, unsigned char*, ULONG,
                                        ULONG);
    typedef LONG (WINAPI* HashDataFn)(void*, unsigned char*, ULONG, ULONG);
    typedef LONG (WINAPI* FinishHashFn)(void*, unsigned char*, ULONG,
                                        ULONG);
    typedef LONG (WINAPI* DestroyHashFn)(void*);
    typedef LONG (WINAPI* CloseAlgFn)(void*, ULONG);
    HMODULE bcrypt = LoadLibraryW(L"bcrypt.dll");
    if (!bcrypt) {
        Log("update sha256: bcrypt.dll load failed err=%lu",
            GetLastError());
        return false;
    }
    auto openAlg = (OpenAlgFn)GetProcAddress(
        bcrypt, "BCryptOpenAlgorithmProvider");
    auto createHash = (CreateHashFn)GetProcAddress(
        bcrypt, "BCryptCreateHash");
    auto hashData = (HashDataFn)GetProcAddress(bcrypt, "BCryptHashData");
    auto finishHash = (FinishHashFn)GetProcAddress(
        bcrypt, "BCryptFinishHash");
    auto destroyHash = (DestroyHashFn)GetProcAddress(
        bcrypt, "BCryptDestroyHash");
    auto closeAlg = (CloseAlgFn)GetProcAddress(
        bcrypt, "BCryptCloseAlgorithmProvider");
    bool ok = false;
    void* alg = nullptr; void* hash = nullptr;
    LONG st = -1;
    FILE* f = nullptr;
    if (!openAlg || !createHash || !hashData || !finishHash ||
        !destroyHash || !closeAlg) {
        Log("update sha256: bcrypt entry point missing");
        goto done;
    }
    st = openAlg(&alg, L"SHA256", nullptr, 0);
    if (st != 0) { Log("update sha256: open alg status=0x%08lX",
                       (unsigned long)st); goto done; }
    st = createHash(alg, &hash, nullptr, 0, nullptr, 0, 0);
    if (st != 0) { Log("update sha256: create hash status=0x%08lX",
                       (unsigned long)st); goto done; }
    f = _wfopen(path.c_str(), L"rb");
    if (!f) { Log("update sha256: open file failed err=%lu",
                  GetLastError()); goto done; }
    {
        unsigned char buf[65536]; size_t n;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
            st = hashData(hash, buf, (ULONG)n, 0);
            if (st != 0) break;
        }
        if (st == 0 && ferror(f)) st = -2;
    }
    fclose(f); f = nullptr;
    if (st != 0) { Log("update sha256: hash data status=0x%08lX",
                       (unsigned long)st); goto done; }
    {
        unsigned char digest[32];
        st = finishHash(hash, digest, sizeof(digest), 0);
        if (st != 0) { Log("update sha256: finish status=0x%08lX",
                           (unsigned long)st); goto done; }
        char hex[65];
        for (int i = 0; i < 32; i++)
            snprintf(hex + i * 2, 3, "%02x", digest[i]);
        hexOut = hex;
        ok = true;
    }
done:
    if (f) fclose(f);
    if (hash && destroyHash) destroyHash(hash);
    if (alg && closeAlg) closeAlg(alg, 0);
    FreeLibrary(bcrypt);
    return ok;
}
static bool IsAmd64Pe(const std::wstring& path) {
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    unsigned char hdr[4096];
    size_t n = fread(hdr, 1, sizeof(hdr), f);
    fclose(f);
    if (n < 0x40 || hdr[0] != 'M' || hdr[1] != 'Z') return false;
    uint32_t peOff;
    memcpy(&peOff, hdr + 0x3C, 4);
    if (peOff + 6 > n) return false;
    if (memcmp(hdr + peOff, "PE\0\0", 4) != 0) return false;
    uint16_t machine;
    memcpy(&machine, hdr + peOff + 4, 2);
    return machine == 0x8664; // AMD64
}
static std::wstring QuoteArg(const std::wstring& s) {
    return L"\"" + s + L"\"";
}
static bool RunHiddenWait(const std::wstring& cmd,
                          const std::wstring& cwd, DWORD timeoutMs,
                          DWORD& exitCode) {
    STARTUPINFOW si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(0);
    BOOL ok = CreateProcessW(nullptr, buf.data(), nullptr, nullptr,
                             FALSE, CREATE_NO_WINDOW, nullptr,
                             cwd.empty() ? nullptr : cwd.c_str(),
                             &si, &pi);
    if (!ok) {
        Log("update run: CreateProcess failed err=%lu cmd=%s",
            GetLastError(), ToUtf8(cmd.c_str()).c_str());
        return false;
    }
    DWORD wait = WaitForSingleObject(pi.hProcess, timeoutMs);
    if (wait != WAIT_OBJECT_0) {
        Log("update run: timeout %lu ms, terminating", timeoutMs);
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 5000);
    }
    exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return wait == WAIT_OBJECT_0;
}
static std::wstring UpdatePartPath() {
    return ExeDir() + L"\\LunaControl-update.zip.part";
}
static std::wstring UpdateStagingDir() {
    return ExeDir() + L"\\LunaControl-update-staging";
}
static std::wstring UpdateStagingExe() {
    return UpdateStagingDir() + L"\\LunaControl.exe";
}
static std::wstring UpdateMarkerPath() {
    return ExeDir() + L"\\LunaControl-update-ok.txt";
}
// Extract exactly LunaControl.exe from the verified zip with the
// built-in tar.exe. The user's ini is never read or written here.
static bool ExtractUpdateExe(const std::wstring& zipPath) {
    std::wstring staging = UpdateStagingDir();
    std::wstring exe = UpdateStagingExe();
    CreateDirectoryW(staging.c_str(), nullptr);
    DeleteFileW(exe.c_str());
    wchar_t sysDir[MAX_PATH] = {};
    UINT sysLen = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (!sysLen || sysLen >= MAX_PATH) {
        Log("update extract: GetSystemDirectory failed err=%lu",
            GetLastError());
        return false;
    }
    std::wstring tar = std::wstring(sysDir) + L"\\tar.exe";
    if (GetFileAttributesW(tar.c_str()) == INVALID_FILE_ATTRIBUTES) {
        Log("update extract: tar.exe not found at %s",
            ToUtf8(tar.c_str()).c_str());
        return false;
    }
    std::wstring cmd = QuoteArg(tar) + L" -xf " + QuoteArg(zipPath) +
        L" -C " + QuoteArg(staging) + L" LunaControl.exe";
    DWORD exitCode = 1;
    bool ran = RunHiddenWait(cmd, ExeDir(), 60000, exitCode);
    DWORD attrs = GetFileAttributesW(exe.c_str());
    unsigned long long size = FileSize64(exe);
    bool pe = attrs != INVALID_FILE_ATTRIBUTES &&
        !(attrs & FILE_ATTRIBUTE_DIRECTORY) &&
        !(attrs & FILE_ATTRIBUTE_REPARSE_POINT) &&
        size >= 100000 && size <= 64ull * 1024 * 1024 &&
        IsAmd64Pe(exe);
    Log("update extract: ran=%d exit=%lu exeSize=%llu peAmd64=%d",
        ran ? 1 : 0, exitCode, size, pe ? 1 : 0);
    if (!ran || exitCode != 0 || !pe) {
        DeleteFileW(exe.c_str());
        return false;
    }
    return true;
}
// After a verified update starts, remove the .old backup and the
// staging leftovers. The helper still runs from .old for a moment,
// so retry for up to a minute. The marker is the helper's to
// delete; removing it here could make a slow helper roll back a
// healthy start.
static DWORD WINAPI UpdateCleanupThread(LPVOID) {
    std::wstring oldExe = ExePath() + L".old";
    for (int i = 0; i < 120; i++) {
        bool oldGone = DeleteFileW(oldExe.c_str()) ||
            GetFileAttributesW(oldExe.c_str()) ==
                INVALID_FILE_ATTRIBUTES;
        DeleteFileW(UpdatePartPath().c_str());
        DeleteFileW(UpdateStagingExe().c_str());
        RemoveDirectoryW(UpdateStagingDir().c_str());
        if (oldGone && i >= 4) {
            Log("update cleanup: .old backup and staging removed");
            return 0;
        }
        Sleep(500);
    }
    Log("update cleanup: .old backup still present err=%lu",
        GetLastError());
    return 0;
}
static void MarkUpdateStarted(const std::wstring& token) {
    std::string body = "token=" + ToUtf8(token.c_str()) +
        "\nversion=" + LC_VERSION + "\n";
    bool ok = WriteFileBytes(UpdateMarkerPath(), body);
    Log("update verify: new version started, marker written ok=%d",
        ok ? 1 : 0);
    HANDLE th = CreateThread(nullptr, 0, UpdateCleanupThread,
                             nullptr, 0, nullptr);
    if (th) CloseHandle(th);
}
// Helper mode, run from LunaControl.exe.old after replacement:
// wait for the old process to exit, launch the new exe, wait for
// its success marker, roll back to .old if it never appears.
static int RunUpdateHelper(int argc, LPWSTR* argv) {
    // argv: --update-helper <parentPid> <currentExe> <oldExe> <token>
    if (argc < 6) return 2;
    DWORD parentPid = (DWORD)_wtoi(argv[2]);
    std::wstring current = argv[3], oldExe = argv[4], token = argv[5];
    std::wstring dir = ExeDir();
    auto sameDir = [&](const std::wstring& p) {
        size_t pos = p.find_last_of(L"\\/");
        return pos != std::wstring::npos &&
            _wcsicmp(p.substr(0, pos).c_str(), dir.c_str()) == 0;
    };
    bool tokenOk = token.size() >= 8;
    for (wchar_t c : token)
        if (!iswalnum(c) && c != L'-') tokenOk = false;
    if (!parentPid || !sameDir(current) || !sameDir(oldExe) ||
        _wcsicmp(oldExe.c_str(), (current + L".old").c_str()) != 0 ||
        !tokenOk)
        return 2;
    if (!g_log)
        g_log = _wfopen((dir + L"\\lunacontrol.log").c_str(), L"ab");
    Log("update helper: start parentPid=%lu current=%s",
        parentPid, ToUtf8(current.c_str()).c_str());
    HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, parentPid);
    if (parent) {
        DWORD wait = WaitForSingleObject(parent, 120000);
        Log("update helper: parent exit wait=%lu err=%lu",
            wait, wait == WAIT_OBJECT_0 ? 0 : GetLastError());
        CloseHandle(parent);
        if (wait != WAIT_OBJECT_0) {
            Log("update helper: parent still running, aborting; "
                "new exe left in place, .old kept");
            return 3;
        }
    } else {
        Log("update helper: parent already gone err=%lu",
            GetLastError());
    }
    if (!g_log)
        g_log = _wfopen((dir + L"\\lunacontrol.log").c_str(), L"ab");
    DeleteFileW(UpdateMarkerPath().c_str());
    bool admin = IsUserAnAdmin() != FALSE;
    std::wstring args = QuoteArg(current) +
        (admin ? L" --elevated" : L"") +
        L" --update-verify " + token;
    STARTUPINFOW si{}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(args.begin(), args.end());
    buf.push_back(0);
    BOOL launched = CreateProcessW(current.c_str(), buf.data(),
                                   nullptr, nullptr, FALSE, 0,
                                   nullptr, dir.c_str(), &si, &pi);
    DWORD launchErr = launched ? 0 : GetLastError();
    Log("update helper: launch new exe ok=%d err=%lu admin=%d",
        launched ? 1 : 0, launchErr, admin ? 1 : 0);
    bool success = false;
    DWORD exitedAt = 0;
    if (launched) {
        DWORD start = GetTickCount();
        while (GetTickCount() - start < 120000) {
            std::string marker;
            if (ReadFileBytes(UpdateMarkerPath(), marker) &&
                marker.find(ToUtf8(token.c_str())) !=
                    std::string::npos) {
                success = true;
                break;
            }
            DWORD code = 0;
            if (!exitedAt && GetExitCodeProcess(pi.hProcess, &code) &&
                code != STILL_ACTIVE) {
                exitedAt = GetTickCount();
                Log("update helper: launcher exited code=%lu, "
                    "waiting for marker (elevation?)", code);
            }
            // Launcher gone and no marker after a grace period:
            // the new version did not start (crash or UAC declined).
            if (exitedAt && GetTickCount() - exitedAt > 20000)
                break;
            Sleep(250);
        }
    }
    if (success) {
        Log("update helper: new version confirmed started, done");
        DeleteFileW(UpdateMarkerPath().c_str());
        if (launched) { CloseHandle(pi.hThread);
                        CloseHandle(pi.hProcess); }
        return 0;
    }
    Log("update helper: new version did not confirm start, "
        "rolling back");
    if (launched) {
        DWORD code = 0;
        if (GetExitCodeProcess(pi.hProcess, &code) &&
            code == STILL_ACTIVE) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 5000);
            Log("update helper: terminated hung new exe");
        }
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    }
    std::wstring failed = current + L".failed";
    DeleteFileW(failed.c_str());
    BOOL movedFailed = MoveFileW(current.c_str(), failed.c_str());
    DWORD moveErr = movedFailed ? 0 : GetLastError();
    BOOL restored = FALSE; DWORD restoreErr = 0;
    if (movedFailed) {
        restored = MoveFileW(oldExe.c_str(), current.c_str());
        restoreErr = restored ? 0 : GetLastError();
    }
    Log("update helper: rollback failedExeMoved=%d err=%lu "
        "oldRestored=%d err=%lu",
        movedFailed ? 1 : 0, moveErr, restored ? 1 : 0, restoreErr);
    std::wstring launchExe = restored ? current : oldExe;
    std::wstring rargs = QuoteArg(launchExe) +
        (admin ? L" --elevated" : L"");
    std::vector<wchar_t> rbuf(rargs.begin(), rargs.end());
    rbuf.push_back(0);
    PROCESS_INFORMATION rpi{};
    BOOL relaunched = CreateProcessW(launchExe.c_str(), rbuf.data(),
                                     nullptr, nullptr, FALSE, 0,
                                     nullptr, dir.c_str(), &si, &rpi);
    Log("update helper: relaunch %s ok=%d err=%lu",
        restored ? "restored exe" : ".old exe",
        relaunched ? 1 : 0, relaunched ? 0 : GetLastError());
    if (relaunched) { CloseHandle(rpi.hThread);
                      CloseHandle(rpi.hProcess); }
    DeleteFileW(UpdateMarkerPath().c_str());
    return relaunched ? 4 : 5;
}

// v2.9.0 what's new: changelog of the found release in the panel,
// in the panel language, without going to GitHub. Release body
// format: two sections headed "## English" and "## Русский"
// (EN/RU variants accepted); no sections -> whole body as-is.
static std::wstring ChangelogPath() {
    return ExeDir() + L"\\lunacontrol-changelog.txt";
}
static std::wstring NormalizeVersionTag(std::wstring v) {
    while (!v.empty() && (v.front() == L' ' || v.front() == L'\t' ||
                          v.front() == L'\r' || v.front() == L'\n'))
        v.erase(v.begin());
    while (!v.empty() && (v.back() == L' ' || v.back() == L'\t' ||
                          v.back() == L'\r' || v.back() == L'\n'))
        v.pop_back();
    if (!v.empty() && (v[0] == L'v' || v[0] == L'V')) v.erase(v.begin());
    return v;
}
static void SaveChangelogForUpdate(const std::wstring& tag,
                                   const std::wstring& name,
                                   const std::wstring& body) {
    if (tag.empty() || body.empty()) {
        Log("whatsnew save skipped: tag/body empty");
        return;
    }
    std::string data = "version=" + ToUtf8(tag.c_str()) +
        "\nname=" + ToUtf8(name.c_str()) + "\n\n" +
        ToUtf8(body.c_str());
    bool ok = WriteFileBytes(ChangelogPath(), data);
    Log("whatsnew changelog saved tag=%s bytes=%zu ok=%d",
        ToUtf8(tag.c_str()).c_str(), data.size(), ok ? 1 : 0);
    if (ok) {
        g_savedChangelogTag = tag;
        g_savedChangelogName = name;
        g_savedChangelogBody = body;
    }
}
static bool LoadSavedChangelog() {
    std::string data;
    if (!ReadFileBytes(ChangelogPath(), data) || data.empty())
        return false;
    size_t split = data.find("\n\n");
    if (split == std::string::npos) return false;
    std::string head = data.substr(0, split);
    auto field = [&](const char* key) -> std::string {
        std::string pat = std::string(key) + "=";
        size_t pos = 0;
        while (pos < head.size()) {
            size_t eol = head.find('\n', pos);
            std::string line = head.substr(
                pos, eol == std::string::npos ? std::string::npos
                                              : eol - pos);
            if (line.rfind(pat, 0) == 0) return line.substr(pat.size());
            if (eol == std::string::npos) break;
            pos = eol + 1;
        }
        return "";
    };
    g_savedChangelogTag = WideFromUtf8(field("version"));
    g_savedChangelogName = WideFromUtf8(field("name"));
    g_savedChangelogBody = WideFromUtf8(data.substr(split + 2));
    bool ok = !g_savedChangelogTag.empty() &&
              !g_savedChangelogBody.empty();
    Log("whatsnew saved changelog loaded ok=%d tag=%s bytes=%zu",
        ok ? 1 : 0, ToUtf8(g_savedChangelogTag.c_str()).c_str(),
        g_savedChangelogBody.size());
    return ok;
}
static std::wstring TrimWide(std::wstring s) {
    auto ws = [](wchar_t c) {
        return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n';
    };
    while (!s.empty() && ws(s.front())) s.erase(s.begin());
    while (!s.empty() && ws(s.back())) s.pop_back();
    return s;
}
static std::wstring LowerWide(std::wstring s) {
    for (wchar_t& c : s) {
        if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
        else if (c >= 0x0410 && c <= 0x042F)
            c = (wchar_t)(c - 0x0410 + 0x0430); // Cyrillic А-Я
        else if (c == 0x0401) c = 0x0451;       // Ё
    }
    return s;
}
// -1 not a language heading, 0 Russian, 1 English.
static int ChangelogHeadingLang(const std::wstring& rawLine) {
    std::wstring line = TrimWide(rawLine);
    size_t hashes = 0;
    while (hashes < line.size() && line[hashes] == L'#') hashes++;
    if (hashes == 0 || hashes > 6) return -1;
    std::wstring text = LowerWide(TrimWide(line.substr(hashes)));
    while (!text.empty() && (text.back() == L':' || text.back() == L'#'))
        text.pop_back();
    text = TrimWide(text);
    if (text == L"english" || text == L"en" ||
        text.rfind(L"english ", 0) == 0 ||
        text.rfind(L"en ", 0) == 0 ||
        text.rfind(L"en/", 0) == 0)
        return 1;
    if (text == L"\u0440\u0443\u0441\u0441\u043a\u0438\u0439" ||
        text == L"ru" || text == L"russian" ||
        text.rfind(L"\u0440\u0443\u0441\u0441\u043a\u0438\u0439 ", 0) == 0 ||
        text.rfind(L"ru ", 0) == 0 ||
        text.rfind(L"ru/", 0) == 0 ||
        text.rfind(L"russian ", 0) == 0)
        return 0;
    return -1;
}
static std::vector<std::wstring> SplitLines(const std::wstring& text) {
    std::vector<std::wstring> lines;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t eol = text.find(L'\n', pos);
        std::wstring line = text.substr(
            pos, eol == std::string::npos ? std::string::npos
                                          : eol - pos);
        if (!line.empty() && line.back() == L'\r') line.pop_back();
        lines.push_back(line);
        if (eol == std::string::npos) break;
        pos = eol + 1;
    }
    return lines;
}
static std::wstring StripHtmlAndEntities(std::wstring s) {
    std::wstring out;
    bool inTag = false;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == L'<') { inTag = true; continue; }
        if (s[i] == L'>' && inTag) { inTag = false; continue; }
        if (!inTag) out += s[i];
    }
    auto repl = [&](const wchar_t* from, const wchar_t* to) {
        std::wstring f = from, t = to;
        size_t pos = 0;
        while ((pos = out.find(f, pos)) != std::wstring::npos) {
            out.replace(pos, f.size(), t);
            pos += t.size();
        }
    };
    repl(L"&amp;", L"&"); repl(L"&lt;", L"<"); repl(L"&gt;", L">");
    repl(L"&quot;", L"\""); repl(L"&#39;", L"'");
    repl(L"&apos;", L"'"); repl(L"&nbsp;", L" ");
    return out;
}
static std::wstring MarkdownLineToText(std::wstring line) {
    line = StripHtmlAndEntities(line);
    // Images ![alt](url) -> alt; links [text](url) -> text (url).
    for (int guard = 0; guard < 32; guard++) {
        size_t open = line.find(L"](");
        if (open == std::wstring::npos) break;
        size_t close = line.find(L')', open + 2);
        size_t bracket = line.rfind(L'[', open);
        if (close == std::wstring::npos ||
            bracket == std::wstring::npos) break;
        std::wstring text = line.substr(bracket + 1, open - bracket - 1);
        std::wstring url = line.substr(open + 2, close - open - 2);
        size_t start = bracket;
        bool image = bracket > 0 && line[bracket - 1] == L'!';
        if (image) start = bracket - 1;
        std::wstring shown = text;
        if (!image && !url.empty() && url != text)
            shown += L" (" + url + L")";
        line.replace(start, close - start + 1, shown);
    }
    std::wstring trimmed = TrimWide(line);
    // Horizontal rule.
    if (trimmed.size() >= 3 &&
        trimmed.find_first_not_of(L"-*_ ") == std::wstring::npos)
        return L"";
    // Heading -> plain text line.
    if (!trimmed.empty() && trimmed[0] == L'#') {
        size_t h = 0;
        while (h < trimmed.size() && trimmed[h] == L'#') h++;
        if (h < trimmed.size() && trimmed[h] == L' ')
            return TrimWide(trimmed.substr(h));
    }
    // Blockquote.
    if (!trimmed.empty() && trimmed[0] == L'>')
        trimmed = TrimWide(trimmed.substr(1));
    // Table separator row.
    if (!trimmed.empty() && trimmed[0] == L'|' &&
        trimmed.find_first_not_of(L"|-: ") == std::wstring::npos)
        return L"";
    if (trimmed.find(L'|') != std::wstring::npos) {
        std::wstring t;
        for (wchar_t c : trimmed) t += (c == L'|' ? L' ' : c);
        trimmed = TrimWide(t);
    }
    // Bullet list.
    if (trimmed.size() > 2 &&
        (trimmed[0] == L'-' || trimmed[0] == L'*' ||
         trimmed[0] == L'+') && trimmed[1] == L' ')
        trimmed = L"\u2022 " + TrimWide(trimmed.substr(2));
    // Emphasis/code markers.
    std::wstring out;
    for (size_t i = 0; i < trimmed.size(); i++) {
        if (trimmed.compare(i, 2, L"**") == 0 ||
            trimmed.compare(i, 2, L"__") == 0 ||
            trimmed.compare(i, 2, L"~~") == 0) { i++; continue; }
        if (trimmed[i] == L'`') continue;
        out += trimmed[i];
    }
    return out;
}
static std::wstring FormatChangelog(const std::wstring& body,
                                    int lang, int& sectionLang) {
    auto lines = SplitLines(body);
    int start = -1, end = (int)lines.size();
    sectionLang = -1;
    // Preferred language section first, other language as fallback.
    for (int pass = 0; pass < 2 && start < 0; pass++) {
        int want = pass == 0 ? lang : 1 - lang;
        for (int i = 0; i < (int)lines.size(); i++) {
            if (ChangelogHeadingLang(lines[i]) != want) continue;
            start = i + 1; sectionLang = want;
            end = (int)lines.size();
            for (int j = start; j < (int)lines.size(); j++) {
                int hl = ChangelogHeadingLang(lines[j]);
                if (hl >= 0 && hl != want) { end = j; break; }
            }
            break;
        }
    }
    if (start < 0) { start = 0; end = (int)lines.size(); }
    std::wstring out;
    int blankRun = 0;
    for (int i = start; i < end; i++) {
        std::wstring line = MarkdownLineToText(lines[i]);
        if (TrimWide(line).empty()) {
            if (++blankRun > 1 || out.empty()) continue;
            out += L"\r\n";
            continue;
        }
        blankRun = 0;
        out += line + L"\r\n";
    }
    return TrimWide(out);
}
static void RefreshUpdateButtons(); // defined below
static LRESULT CALLBACK WhatsNewProc(HWND hwnd, UINT msg,
                                     WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_COMMAND:
            if (LOWORD(wp) == IDC_WHATSNEW_CLOSE) {
                ShowWindow(hwnd, SW_HIDE);
                Log("whatsnew window closed by button");
                if (g_hwnd) ForcePanelForeground("whatsnew close");
                return 0;
            }
            break;
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) {
                ShowWindow(hwnd, SW_HIDE);
                Log("whatsnew window closed by Esc");
                return 0;
            }
            break;
        case WM_CLOSE:
            ShowWindow(hwnd, SW_HIDE);
            Log("whatsnew window closed by WM_CLOSE");
            return 0;
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORSTATIC: {
            HDC dc = (HDC)wp;
            SetTextColor(dc, COL_TEXT);
            SetBkMode(dc, OPAQUE);
            SetBkColor(dc, COL_BG);
            // Stock DC_BRUSH, never a deletable brush object:
            // controls cache the returned handle, and palette
            // changes delete the old g_brBg (black slider rects,
            // 2027-01-01). Color is set per paint, always current.
            SetDCBrushColor(dc, COL_BG);
            return (LRESULT)GetStockObject(DC_BRUSH);
        }
        case WM_ERASEBKGND: {
            RECT rc; GetClientRect(hwnd, &rc);
            FillRect((HDC)wp, &rc, g_brBg);
            return 1;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
static bool WhatsNewWindowVisible() {
    return g_hWhatsNew && IsWindowVisible(g_hWhatsNew);
}
static void WhatsNewCloseWindow(const char* why) {
    if (!WhatsNewWindowVisible()) return;
    ShowWindow(g_hWhatsNew, SW_HIDE);
    Log("whatsnew window closed (%s)", why);
    if (g_hwnd && IsWindowVisible(g_hwnd))
        ForcePanelForeground("whatsnew close");
}
static void WhatsNewNavScroll(int lines) {
    if (!WhatsNewWindowVisible() || !g_hWhatsNewText) return;
    SendMessageW(g_hWhatsNewText, EM_LINESCROLL, 0, lines);
}
static void MarkWhatsNewShown(const std::wstring& tag) {
    std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
    WritePrivateProfileStringW(L"update", L"changelog_shown_version",
                               tag.c_str(), ini.c_str());
    g_whatsNewPending = false;
    Log("whatsnew marked shown version=%s",
        ToUtf8(tag.c_str()).c_str());
}
static void ShowWhatsNew(bool preferSaved) {
    bool useSaved = preferSaved ||
        (g_updateBody.empty() && !g_savedChangelogBody.empty());
    std::wstring tag = useSaved ? g_savedChangelogTag : g_updateTag;
    std::wstring name = useSaved ? g_savedChangelogName : g_updateName;
    std::wstring body = useSaved ? g_savedChangelogBody : g_updateBody;
    if (body.empty()) {
        SetStatus(T(L"Список изменений недоступен — сначала проверь обновления"));
        Log("whatsnew open failed: no changelog body saved=%d",
            useSaved ? 1 : 0);
        return;
    }
    int sectionLang = -1;
    std::wstring text = FormatChangelog(body, g_lang, sectionLang);
    if (text.empty()) {
        wchar_t b[160];
        swprintf(b, 160, T(L"Список изменений для %s пуст"),
                 tag.c_str());
        SetStatus(b);
        Log("whatsnew open failed: empty after format tag=%s",
            ToUtf8(tag.c_str()).c_str());
        return;
    }
    if (!g_hWhatsNew) {
        WNDCLASSW wc{}; wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = WhatsNewProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = g_brBg;
        wc.lpszClassName = L"LunaControlWhatsNew";
        RegisterClassW(&wc);
        g_hWhatsNew = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"LunaControlWhatsNew",
            L"LunaControl", WS_POPUP | WS_BORDER, 0, 0, 520, 640,
            g_hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!g_hWhatsNew) {
            Log("whatsnew window create failed err=%lu", GetLastError());
            return;
        }
        g_hWhatsNewTitle = CreateWindowExW(
            0, L"STATIC", L"", WS_CHILD | WS_VISIBLE,
            16, 12, 488, 28, g_hWhatsNew, nullptr,
            GetModuleHandleW(nullptr), nullptr);
        SendMessageW(g_hWhatsNewTitle, WM_SETFONT,
                     (WPARAM)g_fontBold, TRUE);
        g_hWhatsNewText = CreateWindowExW(
            WS_EX_CLIENTEDGE, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE |
            ES_READONLY | ES_AUTOVSCROLL | ES_WANTRETURN,
            16, 48, 488, 516, g_hWhatsNew, nullptr,
            GetModuleHandleW(nullptr), nullptr);
        SendMessageW(g_hWhatsNewText, WM_SETFONT, (WPARAM)g_font, TRUE);
        g_hWhatsNewClose = CreateWindowExW(
            0, L"BUTTON", T(L"Закрыть"),
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON | WS_TABSTOP,
            16, 576, 488, 44, g_hWhatsNew,
            (HMENU)(INT_PTR)IDC_WHATSNEW_CLOSE,
            GetModuleHandleW(nullptr), nullptr);
        SendMessageW(g_hWhatsNewClose, WM_SETFONT,
                     (WPARAM)g_font, TRUE);
        RegisterLabel(g_hWhatsNewClose, L"Закрыть");
        Log("whatsnew window created");
    }
    wchar_t title[256];
    swprintf(title, 256, T(L"Что нового: %s"), tag.c_str());
    SetWindowTextW(g_hWhatsNew, title);
    std::wstring head = title;
    if (!name.empty() && name != tag) head += L" — " + name;
    SetWindowTextW(g_hWhatsNewTitle, head.c_str());
    SetWindowTextW(g_hWhatsNewText, text.c_str());
    SendMessageW(g_hWhatsNewText, EM_SETSEL, 0, 0);
    SendMessageW(g_hWhatsNewText, EM_LINESCROLL, 0, -100000);
    RECT work = PanelWorkArea();
    RECT pr{}; if (g_hwnd) GetWindowRect(g_hwnd, &pr);
    int w = 520, h = 640;
    if (w > work.right - work.left - 16)
        w = (int)(work.right - work.left - 16);
    if (h > work.bottom - work.top - 16)
        h = (int)(work.bottom - work.top - 16);
    int x = (int)pr.left - w - 8; // left of the panel, like palette
    if (x < work.left) x = (int)work.left;
    int y = (int)pr.top + 80;
    if (y + h > work.bottom) y = (int)work.bottom - h;
    if (y < work.top) y = (int)work.top;
    // Children follow the real window size.
    MoveWindow(g_hWhatsNewTitle, 16, 12, w - 32, 28, TRUE);
    MoveWindow(g_hWhatsNewText, 16, 48, w - 32, h - 124, TRUE);
    MoveWindow(g_hWhatsNewClose, 16, h - 64, w - 32, 44, TRUE);
    SetWindowPos(g_hWhatsNew, HWND_TOPMOST, x, y, w, h,
                 SWP_SHOWWINDOW);
    SetForegroundWindow(g_hWhatsNew);
    SetFocus(g_hWhatsNewText);
    g_whatsNewShowingSaved = useSaved;
    Log("whatsnew opened tag=%s saved=%d panelLang=%s sectionLang=%s chars=%zu",
        ToUtf8(tag.c_str()).c_str(), useSaved ? 1 : 0,
        g_lang ? "en" : "ru",
        sectionLang == 1 ? "en" : sectionLang == 0 ? "ru" : "none",
        text.size());
    if (useSaved &&
        NormalizeVersionTag(tag) ==
            NormalizeVersionTag(WideFromUtf8(LC_VERSION)))
        MarkWhatsNewShown(tag);
}
static void WhatsNewRefreshLanguage() {
    if (!WhatsNewWindowVisible()) return;
    ShowWhatsNew(g_whatsNewShowingSaved);
}
static void WhatsNewMaybeShowAfterUpdate(const char* why) {
    if (g_savedChangelogBody.empty()) LoadSavedChangelog();
    if (g_savedChangelogTag.empty() || g_savedChangelogBody.empty())
        return;
    if (NormalizeVersionTag(g_savedChangelogTag) !=
        NormalizeVersionTag(WideFromUtf8(LC_VERSION)))
        return;
    wchar_t shown[64] = {};
    std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
    GetPrivateProfileStringW(L"update", L"changelog_shown_version",
                             L"", shown, 64, ini.c_str());
    if (NormalizeVersionTag(shown) ==
        NormalizeVersionTag(g_savedChangelogTag)) {
        g_whatsNewPending = false;
        return;
    }
    g_whatsNewPending = true;
    wchar_t b[192];
    swprintf(b, 192,
             T(L"Обновление установлено: %s — нажми «Что нового»"),
             g_savedChangelogTag.c_str());
    SetStatus(b);
    Log("whatsnew pending after update (%s) tag=%s panelVisible=%d",
        why, ToUtf8(g_savedChangelogTag.c_str()).c_str(),
        g_hwnd && IsWindowVisible(g_hwnd) ? 1 : 0);
    if (g_hwnd && IsWindowVisible(g_hwnd)) {
        ShowWhatsNew(true);
    } else if (g_hwnd) {
        NOTIFYICONDATAW nid{}; nid.cbSize = sizeof(nid);
        nid.hWnd = g_hwnd; nid.uID = 1; nid.uFlags = NIF_INFO;
        wcsncpy(nid.szInfoTitle, L"LunaControl", 63);
        wcsncpy(nid.szInfo, b, 255);
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }
    RefreshUpdateButtons();
}

static std::wstring UpdateIniGet(const wchar_t* key) {
    wchar_t b[1024] = {};
    std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
    GetPrivateProfileStringW(L"update", key, L"", b, 1024, ini.c_str());
    return b;
}
static void UpdateIniSet(const wchar_t* key, const std::wstring& v) {
    std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
    WritePrivateProfileStringW(L"update", key, v.c_str(), ini.c_str());
}
static std::wstring HttpHeaderW(HINTERNET req, DWORD query,
                                const wchar_t* custom = nullptr) {
    DWORD len = 0;
    HttpQueryInfoW(req, query, nullptr, &len, nullptr);
    if (!len) return L"";
    std::wstring v(len / sizeof(wchar_t) + 1, L'\0');
    DWORD got = len;
    if (!HttpQueryInfoW(req, query, &v[0], &got, nullptr)) return L"";
    v.resize(wcslen(v.c_str()));
    (void)custom;
    return v;
}
static bool LoadUpdateCache() {
    std::wstring tag = UpdateIniGet(L"cache_tag");
    if (tag.empty()) return false;
    g_updateTag = tag;
    g_updateUrl = UpdateIniGet(L"cache_url");
    g_updateName = UpdateIniGet(L"cache_name");
    g_updateAssetName = UpdateIniGet(L"cache_asset");
    g_updateAssetUrl = UpdateIniGet(L"cache_asset_url");
    g_updateAssetDigest = ToUtf8(UpdateIniGet(L"cache_digest").c_str());
    g_updateAssetSize = wcstoull(UpdateIniGet(L"cache_size").c_str(),
                                 nullptr, 10);
    return true;
}
static void SaveUpdateCache(const std::wstring& etag) {
    if (!etag.empty()) UpdateIniSet(L"etag", etag);
    UpdateIniSet(L"cache_tag", g_updateTag);
    UpdateIniSet(L"cache_url", g_updateUrl);
    UpdateIniSet(L"cache_name", g_updateName);
    UpdateIniSet(L"cache_asset", g_updateAssetName);
    UpdateIniSet(L"cache_asset_url", g_updateAssetUrl);
    UpdateIniSet(L"cache_digest", WideFromUtf8(g_updateAssetDigest));
    wchar_t b[32]; swprintf(b, 32, L"%llu", g_updateAssetSize);
    UpdateIniSet(L"cache_size", b);
}
// Fallback without the API: github.com/<repo>/releases/latest
// redirects to /releases/tag/<tag>. This only proves the latest
// tag; asset size/sha256 still come from the API reply, so a
// download is never started from the fallback alone.
static std::string FallbackLatestTag(const std::wstring& repo,
                                     const std::wstring& ua) {
    std::wstring url = L"https://github.com/" + repo +
                       L"/releases/latest";
    HINTERNET ses = InternetOpenW(ua.c_str(),
        INTERNET_OPEN_TYPE_PRECONFIG, nullptr, nullptr, 0);
    if (!ses) return "";
    DWORD timeout = 8000;
    InternetSetOptionW(ses, INTERNET_OPTION_CONNECT_TIMEOUT,
                       &timeout, sizeof(timeout));
    InternetSetOptionW(ses, INTERNET_OPTION_RECEIVE_TIMEOUT,
                       &timeout, sizeof(timeout));
    HINTERNET req = InternetOpenUrlW(ses, url.c_str(), nullptr, 0,
        INTERNET_FLAG_RELOAD | INTERNET_FLAG_SECURE |
        INTERNET_FLAG_NO_AUTO_REDIRECT |
        INTERNET_FLAG_NO_CACHE_WRITE, 0);
    std::string tag;
    if (req) {
        DWORD status = HttpStatusCode(req);
        std::wstring loc = HttpHeaderW(req, HTTP_QUERY_LOCATION);
        Log("update fallback redirect http=%lu location=%s",
            status, ToUtf8(loc.c_str()).c_str());
        std::string l = ToUtf8(loc.c_str());
        size_t k = l.rfind("/tag/");
        if (k != std::string::npos) {
            tag = l.substr(k + 5);
            size_t e = tag.find_first_of("/?#");
            if (e != std::string::npos) tag.resize(e);
        }
        InternetCloseHandle(req);
    } else {
        Log("update fallback: open url failed err=%lu", GetLastError());
    }
    InternetCloseHandle(ses);
    return tag;
}
static DWORD WINAPI UpdateThread(LPVOID) {
    // result: 0 latest, 1 newer, 2 no repo, 3 failed, 4 rate-limited
    int result = 3;
    wchar_t repo[128] = {};
    std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
    GetPrivateProfileStringW(L"update", L"repo", L"XENRIC-405/LunaControl", repo, 128, ini.c_str());
    if (!repo[0]) wcsncpy(repo, L"XENRIC-405/LunaControl", 127);
    if (!repo[0]) {
        Log("update check: repo not set in ini [update] repo=");
        result = 2;
    } else {
        std::wstring url = L"https://api.github.com/repos/";
        url += repo; url += L"/releases/latest";
        std::wstring ua = L"LunaControl/";
        ua += WideFromUtf8(LC_VERSION);
        HINTERNET ses = InternetOpenW(ua.c_str(),
            INTERNET_OPEN_TYPE_PRECONFIG, nullptr, nullptr, 0);
        if (ses) {
            DWORD timeout = 8000;
            InternetSetOptionW(ses, INTERNET_OPTION_CONNECT_TIMEOUT,
                               &timeout, sizeof(timeout));
            InternetSetOptionW(ses, INTERNET_OPTION_RECEIVE_TIMEOUT,
                               &timeout, sizeof(timeout));
            std::wstring etag = UpdateIniGet(L"etag");
            std::wstring headers =
                L"Accept: application/vnd.github+json\r\n";
            if (!etag.empty()) {
                headers += L"If-None-Match: ";
                headers += etag;
                headers += L"\r\n";
            }
            Log("update check etag=%s cacheTag=%s",
                etag.empty() ? "none" : ToUtf8(etag.c_str()).c_str(),
                ToUtf8(UpdateIniGet(L"cache_tag").c_str()).c_str());
            HINTERNET req = InternetOpenUrlW(ses, url.c_str(),
                headers.c_str(), (DWORD)-1,
                INTERNET_FLAG_RELOAD | INTERNET_FLAG_SECURE, 0);
            if (req) {
                DWORD status = HttpStatusCode(req);
                std::string body; char buf[8192]; DWORD got = 0;
                while (body.size() < 1048576 &&
                       InternetReadFile(req, buf, sizeof(buf), &got) && got)
                    body.append(buf, got);
                InternetCloseHandle(req);
                std::string tag = JsonString(body, "tag_name");
                std::string html = JsonString(body, "html_url");
                std::string relName = JsonString(body, "name");
                std::string relBody = JsonString(body, "body");
                std::wstring newEtag = HttpHeaderW(req, HTTP_QUERY_ETAG);
                Log("update check repo=%s http=%lu tag=%s bytes=%zu etag=%s",
                    ToUtf8(repo).c_str(), status, tag.c_str(),
                    body.size(),
                    newEtag.empty() ? "none" :
                        ToUtf8(newEtag.c_str()).c_str());
                if (status == 304 && LoadUpdateCache()) {
                    Log("update check cache used (304) tag=%s",
                        ToUtf8(g_updateTag.c_str()).c_str());
                    result = VersionNewer(ToUtf8(g_updateTag.c_str()))
                                 ? 1 : 0;
                } else if (status == 403 &&
                           (body.find("rate limit") !=
                                std::string::npos ||
                            body.find("API rate limit") !=
                                std::string::npos)) {
                    Log("update check rate-limited by GitHub (403), "
                        "not a panel failure");
                    result = 4;
                    std::string fb = FallbackLatestTag(repo, ua);
                    if (!fb.empty()) {
                        g_updateTag.assign(fb.begin(), fb.end());
                        g_updateUrl = L"https://github.com/" +
                            std::wstring(repo) +
                            L"/releases/tag/" + g_updateTag;
                        g_updateAssetName.clear();
                        g_updateAssetUrl.clear();
                        g_updateAssetDigest.clear();
                        g_updateAssetSize = 0;
                        Log("update check fallback tag=%s newer=%d",
                            fb.c_str(), VersionNewer(fb) ? 1 : 0);
                    } else if (LoadUpdateCache()) {
                        Log("update check cache used after 403 tag=%s",
                            ToUtf8(g_updateTag.c_str()).c_str());
                    }
                } else if (status == 200 && !tag.empty()) {
                    g_updateTag.assign(tag.begin(), tag.end());
                    g_updateUrl.assign(html.begin(), html.end());
                    g_updateName = WideFromUtf8(relName);
                    g_updateBody = WideFromUtf8(relBody);
                    Log("whatsnew release body tag=%s nameChars=%zu bodyChars=%zu",
                        tag.c_str(), g_updateName.size(),
                        g_updateBody.size());
                    ParseReleaseAsset(body, tag); // v2.6.9
                    SaveUpdateCache(newEtag);
                    result = VersionNewer(tag) ? 1 : 0;
                }
            } else {
                Log("update check: open url failed err=%lu", GetLastError());
            }
            InternetCloseHandle(ses);
        }
    }
    InterlockedExchange(&g_updateBusy, 0);
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_UPDATE, (WPARAM)result, 0);
    return 0;
}
static void RefreshUpdateButtons() {
    bool busy = g_updateBusy || g_updateDownloadBusy;
    if (g_hUpdateCheck) EnableWindow(g_hUpdateCheck, !busy);
    if (g_hUpdateDownload) EnableWindow(g_hUpdateDownload, !busy);
    if (g_hUpdateWhatsNew)
        EnableWindow(g_hUpdateWhatsNew,
                     !busy && (!g_updateBody.empty() ||
                               !g_savedChangelogBody.empty()));
    if (g_hUpdateAuto) EnableWindow(g_hUpdateAuto, !busy);
    if (g_hUpdateOpen)
        EnableWindow(g_hUpdateOpen, !g_updateDownloadBusy);
}
static void StartUpdateDownload(); // defined below
static void CheckUpdates(bool manual) {
    Log("update check start manual=%d", manual ? 1 : 0);
    g_updateManual = manual;
    if (g_updateDownloadBusy) return;
    if (InterlockedCompareExchange(&g_updateBusy, 1, 0) != 0) return;
    // A fresh check invalidates the previously parsed asset.
    g_updateAssetName.clear(); g_updateAssetUrl.clear();
    g_updateAssetDigest.clear(); g_updateAssetSize = 0;
    g_updateName.clear(); g_updateBody.clear();
    RefreshUpdateButtons();
    if (manual) SetStatus(T(L"Проверяю обновления…"));
    HANDLE th = CreateThread(nullptr, 0, UpdateThread, nullptr, 0, nullptr);
    if (th) CloseHandle(th);
    else { InterlockedExchange(&g_updateBusy, 0);
           RefreshUpdateButtons(); }
}
static void OnUpdateResult(int result) {
    Log("update check result=%d tag=%s asset=%s size=%llu",
        result, ToUtf8(g_updateTag.c_str()).c_str(),
        ToUtf8(g_updateAssetName.c_str()).c_str(), g_updateAssetSize);
    RefreshUpdateButtons();
    if (result == 2)
        SetStatus(T(L"Репозиторий обновлений не задан (lunacontrol.ini [update] repo=owner/name)"));
    else if (result == 0) {
        SetStatus(T(L"Установлена последняя версия"));
        if (!g_updateBody.empty())
            Log("whatsnew available for latest release tag=%s",
                ToUtf8(g_updateTag.c_str()).c_str());
    }
    else if (result == 1) {
        wchar_t b[160];
        swprintf(b, 160, T(L"Доступна новая версия: %s"), g_updateTag.c_str());
        SetStatus(b);
        if (!IsWindowVisible(g_hwnd)) { // tray balloon when hidden
            NOTIFYICONDATAW nid{}; nid.cbSize = sizeof(nid);
            nid.hWnd = g_hwnd; nid.uID = 1;
            nid.uFlags = NIF_INFO;
            wcsncpy(nid.szInfoTitle, L"LunaControl", 63);
            wcsncpy(nid.szInfo, b, 255);
            Shell_NotifyIconW(NIM_MODIFY, &nid);
        }
    } else if (result == 4) {
        // GitHub rate limit: honest status, no error signal.
        // Automatic checks stay quiet unless a newer tag is known.
        if (!g_updateTag.empty() &&
            VersionNewer(ToUtf8(g_updateTag.c_str()))) {
            wchar_t b[220];
            swprintf(b, 220,
                T(L"GitHub ограничил проверки обновлений; доступна новая версия: %s — скачивание позже или со страницы релиза"),
                g_updateTag.c_str());
            SetStatus(b);
        } else if (g_updateManual) {
            SetStatus(T(L"GitHub временно ограничил проверки обновлений (лимит запросов), попробуйте позже"));
        } else {
            Log("update check rate-limited on startup, status quiet");
        }
    } else
        SetStatus(T(L"Проверка обновлений не удалась — см. лог"));
    if (g_updateDownloadPending) {
        g_updateDownloadPending = false;
        if (result == 1) StartUpdateDownload();
    }
}

// v2.6.9: download the release zip, verify size + sha256,
// extract only LunaControl.exe, then hand over to the .old
// helper for replacement + restart + rollback. The user's
// lunacontrol.ini is never touched.
struct UpdateDownloadJob {
    std::wstring tag, name, url;
    std::string digest;
    unsigned long long size = 0;
};
static DWORD WINAPI UpdateDownloadThread(LPVOID param) {
    UpdateDownloadJob* job = (UpdateDownloadJob*)param;
    int result = 1; // 0 ready to replace, 1 failed
    std::wstring part = UpdatePartPath();
    Log("update download start tag=%s asset=%s size=%llu sha256=%s",
        ToUtf8(job->tag.c_str()).c_str(),
        ToUtf8(job->name.c_str()).c_str(), job->size,
        job->digest.c_str());
    std::wstring ua = L"LunaControl/";
    ua += WideFromUtf8(LC_VERSION);
    HINTERNET ses = InternetOpenW(ua.c_str(),
        INTERNET_OPEN_TYPE_PRECONFIG, nullptr, nullptr, 0);
    if (!ses) {
        Log("update download: InternetOpen failed err=%lu",
            GetLastError());
    } else {
        DWORD connectTimeout = 15000, receiveTimeout = 30000;
        InternetSetOptionW(ses, INTERNET_OPTION_CONNECT_TIMEOUT,
                           &connectTimeout, sizeof(connectTimeout));
        InternetSetOptionW(ses, INTERNET_OPTION_RECEIVE_TIMEOUT,
                           &receiveTimeout, sizeof(receiveTimeout));
        HINTERNET req = InternetOpenUrlW(ses, job->url.c_str(),
            L"Accept: application/octet-stream\r\n", (DWORD)-1,
            INTERNET_FLAG_RELOAD | INTERNET_FLAG_SECURE |
            INTERNET_FLAG_NO_CACHE_WRITE, 0);
        if (!req) {
            Log("update download: open url failed err=%lu",
                GetLastError());
        } else {
            DWORD status = HttpStatusCode(req);
            Log("update download: http=%lu", status);
            if (status == 200) {
                FILE* f = _wfopen(part.c_str(), L"wb");
                if (!f) {
                    Log("update download: cannot create %s err=%lu",
                        ToUtf8(part.c_str()).c_str(), GetLastError());
                } else {
                    unsigned long long total = 0;
                    int lastPct = -1;
                    bool ioOk = true;
                    char buf[65536]; DWORD got = 0;
                    while (InternetReadFile(req, buf, sizeof(buf),
                                            &got) && got) {
                        if (fwrite(buf, 1, got, f) != got) {
                            ioOk = false;
                            Log("update download: write failed "
                                "err=%lu", GetLastError());
                            break;
                        }
                        total += got;
                        if (total > job->size) {
                            ioOk = false;
                            Log("update download: larger than "
                                "expected %llu > %llu",
                                total, job->size);
                            break;
                        }
                        int pct = job->size
                            ? (int)(total * 100 / job->size) : 0;
                        if (pct != lastPct) {
                            lastPct = pct;
                            if (g_hwnd)
                                PostMessageW(g_hwnd,
                                    WM_APP_UPDATE_PROGRESS,
                                    (WPARAM)pct, 0);
                        }
                    }
                    DWORD readErr = GetLastError();
                    fflush(f);
                    fclose(f);
                    unsigned long long onDisk = FileSize64(part);
                    Log("update download: bytes=%llu onDisk=%llu "
                        "expected=%llu ioOk=%d readErr=%lu",
                        total, onDisk, job->size, ioOk ? 1 : 0,
                        readErr);
                    if (ioOk && total == job->size &&
                        onDisk == job->size) {
                        if (g_hwnd)
                            PostMessageW(g_hwnd,
                                WM_APP_UPDATE_PROGRESS, 100, 0);
                        std::string actual;
                        bool hashOk = Sha256File(part, actual) &&
                            LowerAscii(actual) == job->digest;
                        Log("update download: sha256 expected=%s "
                            "actual=%s match=%d",
                            job->digest.c_str(),
                            actual.empty() ? "-" : actual.c_str(),
                            hashOk ? 1 : 0);
                        if (hashOk && ExtractUpdateExe(part))
                            result = 0;
                    }
                }
            }
            InternetCloseHandle(req);
        }
        InternetCloseHandle(ses);
    }
    // The zip is verified and the exe extracted (or the attempt
    // failed): the .part file never stays behind.
    DeleteFileW(part.c_str());
    if (result != 0) DeleteFileW(UpdateStagingExe().c_str());
    Log("update download done result=%d (0=ready, 1=failed)", result);
    delete job;
    // g_updateDownloadBusy stays set until the main thread has
    // applied or reported the result, so no second download can
    // race the staging exe.
    if (!g_hwnd || !PostMessageW(g_hwnd, WM_APP_UPDATE_DOWNLOAD,
                                 (WPARAM)result, 0))
        InterlockedExchange(&g_updateDownloadBusy, 0);
    return 0;
}
static void StartUpdateDownload() {
    if (g_updateBusy || g_updateDownloadBusy) return;
    if (g_updateTag.empty()) {
        // One press does check -> confirm -> download.
        g_updateDownloadPending = true;
        Log("update download: no check yet, checking first");
        CheckUpdates(true);
        return;
    }
    if (!VersionNewer(ToUtf8(g_updateTag.c_str()))) {
        SetStatus(T(L"Установлена последняя версия"));
        Log("update download: tag=%s is not newer than %s",
            ToUtf8(g_updateTag.c_str()).c_str(), LC_VERSION);
        return;
    }
    if (g_updateAssetName.empty() || g_updateAssetUrl.empty() ||
        g_updateAssetSize == 0 || g_updateAssetDigest.size() != 64) {
        SetStatus(T(L"В релизе нет подходящего архива обновления — открой страницу релиза"));
        Log("update download: no usable asset for tag=%s",
            ToUtf8(g_updateTag.c_str()).c_str());
        return;
    }
    wchar_t msg[512];
    swprintf(msg, 512,
        T(L"Скачать и установить %s?\n\nLunaControl перезапустится. Настройки в lunacontrol.ini не перезаписываются."),
        g_updateTag.c_str());
    if (MessageBoxW(g_hwnd, msg, L"LunaControl",
                    MB_YESNO | MB_ICONQUESTION) != IDYES) {
        Log("update download: cancelled by user");
        return;
    }
    UpdateDownloadJob* job = new UpdateDownloadJob{
        g_updateTag, g_updateAssetName, g_updateAssetUrl,
        g_updateAssetDigest, g_updateAssetSize};
    InterlockedExchange(&g_updateDownloadBusy, 1);
    RefreshUpdateButtons();
    wchar_t b[192];
    swprintf(b, 192, T(L"Скачиваю обновление %s: %d%%"),
             g_updateTag.c_str(), 0);
    SetStatus(b);
    HANDLE th = CreateThread(nullptr, 0, UpdateDownloadThread,
                             job, 0, nullptr);
    if (th) CloseHandle(th);
    else {
        Log("update download: thread create failed err=%lu",
            GetLastError());
        delete job;
        InterlockedExchange(&g_updateDownloadBusy, 0);
        RefreshUpdateButtons();
        SetStatus(T(L"Обновление не удалось — текущая версия не тронута, см. лог"));
    }
}
// Main thread: swap the verified staging exe into place and let
// the .old helper restart + verify + roll back if needed.
static bool ApplyDownloadedUpdate() {
    std::wstring current = ExePath();
    std::wstring oldExe = current + L".old";
    std::wstring failed = current + L".failed";
    std::wstring prevOld = current + L".old.prev";
    std::wstring staging = UpdateStagingExe();
    DeleteFileW(UpdateMarkerPath().c_str());
    if (GetFileAttributesW(oldExe.c_str()) !=
            INVALID_FILE_ATTRIBUTES) {
        DeleteFileW(prevOld.c_str());
        BOOL moved = MoveFileW(oldExe.c_str(), prevOld.c_str());
        Log("update apply: previous .old kept as .old.prev ok=%d "
            "err=%lu", moved ? 1 : 0, moved ? 0 : GetLastError());
        if (!moved) return false;
    }
    BOOL renamed = MoveFileW(current.c_str(), oldExe.c_str());
    Log("update apply: current -> .old ok=%d err=%lu",
        renamed ? 1 : 0, renamed ? 0 : GetLastError());
    if (!renamed) return false;
    BOOL placed = MoveFileW(staging.c_str(), current.c_str());
    Log("update apply: staging -> current ok=%d err=%lu",
        placed ? 1 : 0, placed ? 0 : GetLastError());
    if (!placed) {
        BOOL back = MoveFileW(oldExe.c_str(), current.c_str());
        Log("update apply: rollback rename ok=%d err=%lu",
            back ? 1 : 0, back ? 0 : GetLastError());
        return false;
    }
    wchar_t tokenBuf[64];
    swprintf(tokenBuf, 64, L"%llx-%lu",
             (unsigned long long)GetTickCount64(),
             GetCurrentProcessId());
    std::wstring token = tokenBuf;
    std::wstring args = QuoteArg(oldExe) + L" --update-helper " +
        std::to_wstring(GetCurrentProcessId()) + L" " +
        QuoteArg(current) + L" " + QuoteArg(oldExe) + L" " + token;
    STARTUPINFOW si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(args.begin(), args.end());
    buf.push_back(0);
    BOOL helper = CreateProcessW(oldExe.c_str(), buf.data(),
                                 nullptr, nullptr, FALSE,
                                 CREATE_NO_WINDOW, nullptr,
                                 ExeDir().c_str(), &si, &pi);
    Log("update apply: helper launch ok=%d err=%lu token=%s",
        helper ? 1 : 0, helper ? 0 : GetLastError(),
        ToUtf8(token.c_str()).c_str());
    if (!helper) {
        DeleteFileW(failed.c_str());
        BOOL movedFailed = MoveFileW(current.c_str(),
                                     failed.c_str());
        BOOL back = movedFailed &&
            MoveFileW(oldExe.c_str(), current.c_str());
        Log("update apply: helper failed, rollback moved=%d "
            "restored=%d err=%lu",
            movedFailed ? 1 : 0, back ? 1 : 0,
            back ? 0 : GetLastError());
        return false;
    }
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    RemoveDirectoryW(UpdateStagingDir().c_str());
    SetStatus(T(L"Обновление готово — перезапускаю LunaControl…"));
    Log("update apply: restarting via helper, ini untouched");
    g_quitting = true;
    PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
    return true;
}
static void OnUpdateDownloadResult(int result) {
    InterlockedExchange(&g_updateDownloadBusy, 0);
    RefreshUpdateButtons();
    Log("update download result=%d", result);
    if (result != 0) {
        SetStatus(T(L"Обновление не удалось — текущая версия не тронута, см. лог"));
        return;
    }
    SetStatus(T(L"Проверяю обновление и готовлю перезапуск…"));
    SaveChangelogForUpdate(g_updateTag, g_updateName, g_updateBody);
    if (!ApplyDownloadedUpdate())
        SetStatus(T(L"Обновление не удалось — текущая версия не тронута, см. лог"));
}

// Tray icon (v2.1.0): programmatic moon icon, left click
// toggles panel, right click menu in current language.
static HICON MakeTrayIcon() {
    const int S = 32;
    HDC dc = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP color = CreateCompatibleBitmap(dc, S, S);
    HBITMAP mask = CreateBitmap(S, S, 1, 1, nullptr);
    HGDIOBJ old = SelectObject(mem, color);
    HBRUSH bg = CreateSolidBrush(RGB(24, 26, 32));
    RECT rc{0, 0, S, S}; FillRect(mem, &rc, bg); DeleteObject(bg);
    HBRUSH moon = CreateSolidBrush(RGB(240, 220, 130));
    HGDIOBJ oldBr = SelectObject(mem, moon);
    HPEN pen = CreatePen(PS_SOLID, 1, RGB(240, 220, 130));
    HGDIOBJ oldPen = SelectObject(mem, pen);
    Ellipse(mem, 5, 4, 27, 28); // full moon
    HBRUSH cut = CreateSolidBrush(RGB(24, 26, 32));
    SelectObject(mem, cut);
    HPEN pen2 = CreatePen(PS_SOLID, 1, RGB(24, 26, 32));
    SelectObject(mem, pen2);
    Ellipse(mem, 14, 2, 32, 24); // crescent cut
    SelectObject(mem, oldBr); SelectObject(mem, oldPen);
    SelectObject(mem, old);
    DeleteObject(moon); DeleteObject(cut);
    DeleteObject(pen); DeleteObject(pen2);
    DeleteDC(mem); ReleaseDC(nullptr, dc);
    ICONINFO ii{}; ii.fIcon = TRUE; ii.hbmColor = color; ii.hbmMask = mask;
    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(color); DeleteObject(mask);
    return icon;
}
static void TrayAdd() {
    NOTIFYICONDATAW nid{}; nid.cbSize = sizeof(nid);
    nid.hWnd = g_hwnd; nid.uID = 1;
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WM_APP_TRAY;
    nid.hIcon = (HICON)LoadImageW(GetModuleHandleW(nullptr),
        MAKEINTRESOURCEW(1), IMAGE_ICON, 32, 32, LR_DEFAULTCOLOR);
    bool iconFromResource = nid.hIcon != nullptr;
    if (!nid.hIcon) nid.hIcon = MakeTrayIcon(); // fallback drawn moon
    wcsncpy(nid.szTip, L"LunaControl v2.11.0", 127);
    BOOL ok = Shell_NotifyIconW(NIM_ADD, &nid);
    Log("tray icon add ok=%d err=%lu", ok ? 1 : 0, GetLastError());
    if (nid.hIcon && !iconFromResource) DestroyIcon(nid.hIcon);
}
static void TrayRemove() {
    NOTIFYICONDATAW nid{}; nid.cbSize = sizeof(nid);
    nid.hWnd = g_hwnd; nid.uID = 1;
    Shell_NotifyIconW(NIM_DELETE, &nid);
}
static void TrayMenu() {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, 7001, T(L"Открыть панель"));
    AppendMenuW(menu, MF_STRING, 7002, T(L"Оверлей вкл/выкл"));
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 7003, T(L"Выход"));
    POINT pt; GetCursorPos(&pt);
    SetForegroundWindow(g_hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, g_hwnd, nullptr);
    DestroyMenu(menu);
}


// ---------- v2.4.8: customizable tiles ----------
// First section, 3 per row, user-configurable count (max 12).
// Blue tile = function on. Actions reuse the existing control
// handlers (checkbox BM_CLICK / WM_COMMAND to the same IDs the
// sections use), so behaviour and logging stay identical.
struct TileFuncDef { const char* key; const wchar_t* name; };
static const TileFuncDef TILE_FUNCS[TILE_FUNC_COUNT] = {
    {"tdp", L"TDP"}, {"fps", L"FPS"}, {"overlay", L"Оверлей"},
    {"keyboard", L"Клавиатура"}, {"screenshot", L"Скриншот"},
    {"snip", L"Ножницы"}, {"hibernate", L"Гибернация"},
    {"warm", L"Тёплый"}, {"bluetooth", L"Bluetooth"},
    {"wifi", L"Wi-Fi"}, {"mute", L"Звук"}, {"mic", L"Микрофон"},
    // Test: all eight profiles stay together in the tile
    // picker. Saved tiles use these stable keys in ini, not
    // catalog positions, so reordering cannot turn a saved
    // tile into another function.
    {"profile1", nullptr}, {"profile2", nullptr},
    {"profile3", nullptr}, {"profile4", nullptr},
    {"profile5", nullptr}, {"profile6", nullptr},
    {"profile7", nullptr}, {"profile8", nullptr},
    // v2.6.2: winnext/winprev tiles removed (opening the panel
    // just to switch windows makes little sense); the actions
    // stay in macros, quick actions and button assignments.
    {"sessions", L"Сессии"},
    {"chargelimit", L"Заряд 80%"}, {"boost", L"CPU Boost"},
    // v2.5.9 expanded set; v2.6.1 merged the duplicates the
    // user flagged: separate mode_*/fps_*/epp_* tiles did the
    // same as the cycling tdp/fps tiles, so they are gone from
    // the editor and old ini keys migrate to tdp/fps/epp in
    // TilesLoadIni (logged, duplicates removed).
    {"epp", L"EPP"},
    {"brightness", L"Яркость"}, {"refresh", L"Герцовка"},
    {"volume", L"Громкость"}, {"resolution", L"Разрешение"},
    {"vibration", L"Вибрация"}, {"sticklight", L"Подсветка"},
    {"autoprofile", L"Автопрофиль"}, {"explorer", L"Проводник"},
    {"taskmgr", L"Диспетчер"}, {"kill", L"Завершить"},
    {"stickcursor", L"Стик-курсор"}, // v2.6.3
    {"rsr", L"RSR"}, {"ris", L"RIS"}, // v2.9.0: sharpness cycle tiles
};
static const int TILE_DEFAULTS[6] = {0, 2, 1, 3, 7, 8};
static std::wstring TileFuncName(int fn) {
    if (fn >= 12 && fn <= 19) {
        wchar_t b[32];
        swprintf(b, 32, T(L"Профиль %d"), fn - 11);
        return b;
    }
    if (fn < 0 || fn >= TILE_FUNC_COUNT) fn = 0;
    return T(TILE_FUNCS[fn].name);
}
static bool TileCheckOn(HWND h) {
    return h && SendMessageW(h, BM_GETCHECK, 0, 0) == BST_CHECKED;
}
// v2.6.1: FPS tile honesty. A limit value read from the RTSS
// profile means nothing while RTSS itself is absent or stopped,
// so the tile shows that state and never turns blue for it.
// 0 = not installed, 1 = installed, not running, 2 = running.
static int RtssTileState() {
    if (RtssInstallDir().empty()) return 0;
    return ProcessRunning(L"RTSS.exe") ? 2 : 1;
}
static bool TileFuncActive(int fn) {
    switch (fn) {
        case 0: return g_curMode == MODE_PERF || g_curMode == MODE_CUSTOM;
        case 1: return RtssTileState() == 2 && g_fpsLimit > 0;
        case 2: return OvEmbeddedEnabled() && OvCfgCopy().layout != 2;
        case 7: return g_warmEnabled;
        case 8: return TileCheckOn(g_hBt);
        case 9: return TileCheckOn(g_hWifi);
        case 10: return TileCheckOn(g_hMute);   // muted = blue
        case 11: return TileCheckOn(g_hSysMic); // mic muted = blue
        case 12: case 13: case 14: case 15:
        case 16: case 17: case 18: case 19:
            return g_profiles[fn - 12].filled;
        case 20: return g_sessEnabled;
        case 21: return TileCheckOn(g_hChargeLimit);
        case 22: return TileCheckOn(g_hBoost);
        // case 23 (EPP cycle): no blue, value on second line,
        // like brightness/resolution.
        case 25: return g_curHz == 144;
        case 28: return g_gp.vib > 0;
        case 29: return TileCheckOn(g_hGpLight);
        case 30: return TileCheckOn(g_hAutoEnable);
        case 34: return g_sc.enabled != 0; // v2.6.3
        case 35: return g_rsrState.supported && g_rsrState.enabled;
        case 36: return g_risState.supported && g_risState.enabled;
        default: return false; // momentary actions
    }
}
static bool TileIdActive(int id) {
    if (id < IDC_TILE0 || id >= IDC_TILE0 + TILE_MAX) return false;
    int idx = id - IDC_TILE0;
    if (idx >= g_tileCount) return false;
    return TileFuncActive(g_tileFunc[idx]);
}
static std::wstring TileFuncState(int fn) {
    wchar_t b[64];
    switch (fn) {
        case 0: return ModeName(g_curMode);
        case 1: {
            int rt = RtssTileState(); // v2.6.1 honest RTSS state
            if (rt == 0) return T(L"нет RTSS");
            if (rt == 1) return T(L"RTSS выкл");
            if (g_fpsLimit < 0) return L"--";
            if (g_fpsLimit == 0) return T(L"выкл");
            swprintf(b, 64, L"%d", g_fpsLimit); return b;
        }
        case 2: {
            OvCfg oc = OvCfgCopy();
            if (!oc.enabled) return T(L"выкл");
            int el = OvEffectiveLayout(oc);
            return el == 0 ? T(L"сверху") : el == 1 ? T(L"слева") : T(L"выкл");
        }
        case 7:
            if (!g_warmEnabled) return T(L"выкл");
            swprintf(b, 64, L"%d%%", g_warmIntensity); return b;
        case 8: return TileCheckOn(g_hBt) ? T(L"вкл") : T(L"выкл");
        case 9: return TileCheckOn(g_hWifi) ? T(L"вкл") : T(L"выкл");
        case 10: return TileCheckOn(g_hMute) ? T(L"выкл") : T(L"вкл");
        case 11: return TileCheckOn(g_hSysMic) ? T(L"выкл") : T(L"вкл");
        case 12: case 13: case 14: case 15:
        case 16: case 17: case 18: case 19:
            return g_profiles[fn - 12].filled
                ? ProfileDisplayName(fn - 12) : std::wstring(T(L"пустой"));
        case 20: return g_sessEnabled ? T(L"вкл") : T(L"выкл");
        case 21: return TileCheckOn(g_hChargeLimit) ? T(L"вкл") : T(L"выкл");
        case 22: return TileCheckOn(g_hBoost) ? T(L"вкл") : T(L"выкл");
        case 23:
            swprintf(b, 64, L"EPP %d", SliderVal(g_hEpp)); return b;
        case 24: swprintf(b, 64, L"%d%%", SliderVal(g_hBright)); return b;
        case 25:
            if (g_curHz <= 0) return L"--";
            swprintf(b, 64, L"%d Гц", g_curHz); return b;
        case 26: swprintf(b, 64, L"%d%%", SliderVal(g_hVol)); return b;
        case 27:
            if (g_curResW <= 0) return L"--";
            swprintf(b, 64, L"%d×%d", g_curResW, g_curResH); return b;
        case 28: {
            const wchar_t* names[4] = {L"Выкл", L"Слабая", L"Средняя", L"Сильная"};
            int v = g_gp.vib < 0 ? 0 : (g_gp.vib > 3 ? 3 : g_gp.vib);
            return T(names[v]);
        }
        case 29: return TileCheckOn(g_hGpLight) ? T(L"вкл") : T(L"выкл");
        case 30: return TileCheckOn(g_hAutoEnable) ? T(L"вкл") : T(L"выкл");
        case 34: return g_sc.enabled ? T(L"вкл") : T(L"выкл"); // v2.6.3
        case 35: { // v2.9.0 RSR tile: sharpness / off / no GPU Scaling
            if (!g_rsrState.supported) return L"GPU Scaling";
            if (!g_rsrState.enabled) return T(L"выкл");
            swprintf(b, 64, L"%d", g_rsrState.sharpness); return b;
        }
        case 36: { // v2.9.0 RIS tile
            if (!g_risState.supported) return L"--";
            if (!g_risState.enabled) return T(L"выкл");
            swprintf(b, 64, L"%d", g_risState.sharpness); return b;
        }
        default: return T(L"тап");
    }
}
static void TilesSaveIni() {
    IniSetInt("tiles", "count", g_tileCount);
    for (int i = 0; i < TILE_MAX; i++) {
        char key[16]; snprintf(key, sizeof(key), "tile%d", i);
        std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
        WritePrivateProfileStringA("tiles", key,
            TILE_FUNCS[g_tileFunc[i]].key, ToUtf8(ini.c_str()).c_str());
    }
}
static void TilesLoadIni() {
    if (!IniHasKey("tiles", "count")) {
        // First run with tiles: defaults, merged into the
        // existing ini (user settings untouched), logged.
        g_tileCount = 6;
        for (int i = 0; i < TILE_MAX; i++)
            g_tileFunc[i] = i < 6 ? TILE_DEFAULTS[i] : 0;
        TilesSaveIni();
        Log("tiles: no [tiles] in ini, defaults merged count=6");
        return;
    }
    int n = IniGetInt("tiles", "count", 6);
    if (n < 0) n = 0;
    if (n > TILE_MAX) n = TILE_MAX;
    g_tileCount = n;
    // v2.6.1 migration: v2.5.9 separate mode_*/fps_*/epp_*
    // tiles merged into the cycling tdp/fps/epp tiles. Old
    // keys map to the unified tile, every mapping is logged,
    // and a duplicate created by the merge is removed (also
    // logged) instead of leaving two identical tiles. Tiles
    // the user placed keep their order otherwise.
    static const struct { const char* from; const char* to; }
    TILE_LEGACY[] = {
        {"mode_quiet", "tdp"}, {"mode_balanced", "tdp"},
        {"mode_perf", "tdp"}, {"mode_custom", "tdp"},
        {"fps_off", "fps"}, {"fps30", "fps"}, {"fps40", "fps"},
        {"fps50", "fps"}, {"fps60", "fps"}, {"fps90", "fps"},
        {"fps120", "fps"}, {"fps144", "fps"},
        {"epp_cpu", "epp"}, {"epp_balance", "epp"},
        {"epp_gpu", "epp"},
    };
    char origKey[TILE_MAX][32] = {};
    bool migrated[TILE_MAX] = {};
    bool removed[TILE_MAX] = {}; // dropped tiles (winnext/winprev v2.6.2, gyromouse v2.8.0)
    bool anyMigrated = false;
    for (int i = 0; i < TILE_MAX; i++) {
        char key[16]; snprintf(key, sizeof(key), "tile%d", i);
        std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
        char buf[32] = {};
        GetPrivateProfileStringA("tiles", key, "", buf, sizeof(buf),
                                 ToUtf8(ini.c_str()).c_str());
        snprintf(origKey[i], sizeof(origKey[i]), "%s", buf);
        const char* want = buf;
        if (strcmp(buf, "winnext") == 0 || strcmp(buf, "winprev") == 0 ||
            strcmp(buf, "gyromouse") == 0) // v2.8.0 gyro removed
            removed[i] = true;
        for (auto& m : TILE_LEGACY)
            if (strcmp(buf, m.from) == 0) {
                want = m.to; migrated[i] = true; break;
            }
        g_tileFunc[i] = 0;
        bool found = false;
        for (int f = 0; f < TILE_FUNC_COUNT; f++)
            if (strcmp(want, TILE_FUNCS[f].key) == 0) {
                g_tileFunc[i] = f; found = true; break;
            }
        if (i < g_tileCount && removed[i]) {
            anyMigrated = true;
            Log("tiles migration: tile %d %s removed (%s)", i,
                origKey[i],
                strcmp(origKey[i], "gyromouse") == 0
                    ? "gyro removed in v2.8.0"
                    : "window tiles dropped in v2.6.2");
        } else if (i < g_tileCount && migrated[i]) {
            anyMigrated = true;
            Log("tiles migration: tile %d %s -> %s",
                i, origKey[i], TILE_FUNCS[g_tileFunc[i]].key);
        } else if (i < g_tileCount && !found) {
            Log("tiles: tile %d unknown key '%s', using tdp",
                i, origKey[i]);
        }
    }
    if (anyMigrated) {
        // Remove duplicates the merge created: same function as
        // an earlier kept tile, different original keys, and at
        // least one side came from a legacy key. Intentional
        // identical tiles from before are left alone.
        int keptFunc[TILE_MAX]; char keptKey[TILE_MAX][32] = {};
        bool keptMig[TILE_MAX] = {}; int kept = 0;
        for (int i = 0; i < g_tileCount; i++) {
            if (removed[i]) continue;
            int dupOf = -1;
            for (int k = 0; k < kept; k++)
                if (keptFunc[k] == g_tileFunc[i] &&
                    strcmp(keptKey[k], origKey[i]) != 0 &&
                    (keptMig[k] || migrated[i])) { dupOf = k; break; }
            if (dupOf >= 0) {
                Log("tiles migration: tile %d %s duplicates tile %d "
                    "after merge, removed", i, origKey[i], dupOf);
                continue;
            }
            keptFunc[kept] = g_tileFunc[i];
            snprintf(keptKey[kept], sizeof(keptKey[kept]), "%s",
                     origKey[i]);
            keptMig[kept] = migrated[i];
            kept++;
        }
        for (int i = 0; i < kept; i++) g_tileFunc[i] = keptFunc[i];
        g_tileCount = kept;
        TilesSaveIni();
        Log("tiles migration saved count=%d", g_tileCount);
    }
    if (g_tileSel >= g_tileCount) g_tileSel = g_tileCount > 0 ? g_tileCount - 1 : 0;
    Log("tiles loaded count=%d catalog=profiles1-8-contiguous saved-by-stable-key", g_tileCount);
}
static void TilesResetDefaults() {
    g_tileCount = 6;
    for (int i = 0; i < TILE_MAX; i++)
        g_tileFunc[i] = i < 6 ? TILE_DEFAULTS[i] : 0;
    g_tileSel = 0;
    TilesSaveIni();
    TilesRefresh();
    Log("tiles reset to defaults count=6");
}
static int TilesLayoutDelta() {
    int rows = (g_tileCount + 2) / 3; // base layout reserves 4 rows
    return (rows - 4) * 80 + (g_tilesEditing ? 0 : -48);
}
static void TilesRefresh() {
    for (int i = 0; i < TILE_MAX; i++) {
        if (!g_hTile[i]) continue;
        std::wstring txt = TileFuncName(g_tileFunc[i]) + L"\n" +
                           TileFuncState(g_tileFunc[i]);
        SetWindowTextW(g_hTile[i], txt.c_str());
        InvalidateRect(g_hTile[i], nullptr, TRUE);
    }
    if (g_hTileEdit)
        SetWindowTextW(g_hTileEdit,
                       g_tilesEditing ? T(L"Готово") : T(L"Изменить"));
    if (g_hTileEditLabel) {
        wchar_t b[128];
        if (g_tileCount > 0)
            swprintf(b, 128, T(L"Плитка %d: %s"), g_tileSel + 1,
                     TileFuncName(g_tileFunc[g_tileSel]).c_str());
        else
            swprintf(b, 128, L"%s", T(L"Плитки"));
        SetWindowTextW(g_hTileEditLabel, b);
        InvalidateRect(g_hTileEditLabel, nullptr, TRUE);
    }
    if (g_hTileAdd)
        EnableWindow(g_hTileAdd, g_tileCount < TILE_MAX);
}
static void TileToggleCheck(HWND h) {
    if (h) SendMessageW(h, BM_CLICK, 0, 0); // flips + WM_COMMAND
}
static void TileDoAction(int idx) {
    if (idx < 0 || idx >= g_tileCount) return;
    int fn = g_tileFunc[idx];
    Log("tile %d action %s", idx, TILE_FUNCS[fn].key);
    switch (fn) {
        case 0: { // TDP mode cycle Quiet->Balanced->Perf->Custom
            const long modes[4] = {MODE_QUIET, MODE_BALANCED,
                                   MODE_PERF, MODE_CUSTOM};
            const int ids[4] = {IDC_MODE_QUIET, IDC_MODE_BALANCED,
                                IDC_MODE_PERF, IDC_MODE_CUSTOM};
            int cur = 0;
            for (int i = 0; i < 4; i++)
                if (g_curMode == modes[i]) cur = i;
            SendMessageW(g_hwnd, WM_COMMAND, ids[(cur + 1) % 4], 0);
            break;
        }
        case 1: { // FPS limit cycle: off/30/40/50/60/90/120/144
            // v2.6.1: without a running RTSS there is no limit to
            // cycle; say so instead of showing a fake value.
            int rt = RtssTileState();
            if (rt != 2) {
                Log("tile fps: RTSS state=%d, limit unavailable", rt);
                SetStatus(T(rt == 0
                    ? L"RTSS не установлен — лимит FPS недоступен, установить можно в разделе «Лимит FPS»"
                    : L"RTSS установлен, но не запущен — лимит FPS недоступен, запустить можно в разделе «Лимит FPS»"));
                RefreshRtssSection();
                break;
            }
            int cur = 0;
            for (int i = 0; i < 8; i++)
                if (FPS_VALUES[i] == g_fpsLimit) cur = i;
            SendMessageW(g_hwnd, WM_COMMAND,
                         IDC_FPS0 + (cur + 1) % 8, 0);
            break;
        }
        case 2: OvTileToggle(); break; // v2.8.0: enable/top/left/disable
        case 3: SystemAction(2); break;   // keyboard
        case 4: SystemAction(6); break;   // screenshot
        case 5: SystemAction(10); break;  // snip
        case 6: SystemAction(9); break;   // hibernate
        case 7: { // Warm cycle off/10/20/40/60/80/100% (v2.6.1)
            static const int steps[7] = {0, 10, 20, 40, 60, 80, 100};
            int cur = g_warmEnabled ? g_warmIntensity : 0;
            int next = 0;
            for (int i = 0; i < 7; i++)
                if (steps[i] > cur) { next = steps[i]; break; }
            g_warmEnabled = next > 0;
            if (next > 0) g_warmIntensity = next;
            bool ok = WarmApply("tile");
            if (!ok) g_warmEnabled = false;
            WarmSaveIni();
            WarmSyncUi();
            Log("tile warm: %d%% -> %d%% effective=%d%% ok=%d", cur,
                next, g_warmEffective, ok ? 1 : 0);
            if (!ok)
                SetStatus(T(L"Драйвер отклонил тёплый фильтр — см. лог"));
            else if (g_warmEnabled) {
                wchar_t b[96];
                swprintf(b, 96, T(L"Тёплый фильтр: %d%%"),
                         g_warmIntensity);
                SetStatus(b);
            } else
                SetStatus(T(L"Тёплый фильтр выключен — цвет восстановлен"));
            break;
        }
        case 8: TileToggleCheck(g_hBt); break;
        case 9: TileToggleCheck(g_hWifi); break;
        case 10: TileToggleCheck(g_hMute); break;
        case 11: TileToggleCheck(g_hSysMic); break;
        case 12: case 13: case 14: case 15:
        case 16: case 17: case 18: case 19:
            SendMessageW(g_hwnd, WM_COMMAND,
                         IDC_PROF_APPLY0 + (fn - 12), 0);
            break;
        case 20: TileToggleCheck(g_hSessEnable); break;
        case 21: TileToggleCheck(g_hChargeLimit); break;
        case 22: TileToggleCheck(g_hBoost); break;
        case 23: { // EPP cycle 0/25/50/75/100 (v2.6.1, one tile)
            static const int steps[5] = {0, 25, 50, 75, 100};
            int cur = SliderVal(g_hEpp);
            int next = 0;
            for (int i = 0; i < 5; i++)
                if (steps[i] > cur) { next = steps[i]; break; }
            Log("tile epp: %d -> %d", cur, next);
            SendMessageW(g_hEpp, TBM_SETPOS, TRUE, next);
            UpdateEppLabel();
            SendMessageW(g_hwnd, WM_COMMAND, IDC_APPLY_EPP, 0);
            break;
        }
        case 24: { // brightness cycle 0/25/50/75/100 via slider handler
            int cur = SliderVal(g_hBright);
            int next = cur >= 100 ? 0 : ((cur / 25) + 1) * 25;
            SendMessageW(g_hBright, TBM_SETPOS, TRUE, next);
            SendMessageW(g_hwnd, WM_HSCROLL,
                         MAKELONG(TB_ENDTRACK, 0), (LPARAM)g_hBright);
            break;
        }
        case 25:
            SendMessageW(g_hwnd, WM_COMMAND,
                         g_curHz == 144 ? IDC_HZ60 : IDC_HZ144, 0);
            break;
        case 26: { // volume cycle 0/25/50/75/100 via slider handler
            int cur = SliderVal(g_hVol);
            int next = cur >= 100 ? 0 : ((cur / 25) + 1) * 25;
            SendMessageW(g_hVol, TBM_SETPOS, TRUE, next);
            SendMessageW(g_hwnd, WM_HSCROLL,
                         MAKELONG(TB_ENDTRACK, 0), (LPARAM)g_hVol);
            break;
        }
        case 27: { // resolution cycle through RES_LIST
            int cur = 0;
            for (int i = 0; i < 4; i++)
                if (g_curResW == RES_LIST[i][0] &&
                    g_curResH == RES_LIST[i][1]) cur = i;
            SendMessageW(g_hwnd, WM_COMMAND,
                         IDC_RES0 + (cur + 1) % 4, 0);
            break;
        }
        case 28: // vibration cycle off/weak/medium/strong
            SendMessageW(g_hwnd, WM_COMMAND,
                         IDC_GP_VIB0 + (g_gp.vib + 1) % 4, 0);
            break;
        case 29: TileToggleCheck(g_hGpLight); break;
        case 30: TileToggleCheck(g_hAutoEnable); break;
        case 31: SystemAction(0); break; // explorer
        case 32: SystemAction(1); break; // task manager
        case 33: SystemAction(5); break; // end task, two-tap confirm
        case 34: TileToggleCheck(g_hScEnable); break; // v2.6.3
        case 35: GfxTileCycle(true); break;  // v2.9.0 RSR cycle
        case 36: GfxTileCycle(false); break; // v2.9.0 RIS cycle
    }
    TilesRefresh();
}
static void TileCycleFunc(int idx, int dir) {
    if (idx < 0 || idx >= g_tileCount) return;
    g_tileFunc[idx] = (g_tileFunc[idx] + dir + TILE_FUNC_COUNT) %
                      TILE_FUNC_COUNT;
    TilesSaveIni();
    TilesRefresh();
    Log("tile %d function -> %s", idx, TILE_FUNCS[g_tileFunc[idx]].key);
}
static void TileClicked(int idx) {
    if (idx < 0 || idx >= g_tileCount) return;
    if (g_tilesEditing) {
        g_tileSel = idx;
        TilesRefresh();
        Log("tile edit select %d (%s)", idx,
            TILE_FUNCS[g_tileFunc[idx]].key);
        return;
    }
    TileDoAction(idx);
}
static void TileAddClicked() {
    if (g_tileCount >= TILE_MAX) {
        SetStatus(T(L"Плиток уже максимум — 12"));
        return;
    }
    g_tileFunc[g_tileCount] = 0; // TDP, change with arrows
    g_tileSel = g_tileCount;
    g_tileCount++;
    g_tilesEditing = true; // editor row shows for the new tile
    TilesSaveIni();
    TilesRefresh();
    ApplyAppearanceLayout();
    wchar_t b[160];
    swprintf(b, 160, T(L"Плитка добавлена: %s. Стрелками ниже можно сменить функцию"),
             TileFuncName(g_tileFunc[g_tileSel]).c_str());
    SetStatus(b);
    Log("tile added count=%d", g_tileCount);
}
static void TileRemoveClicked() {
    if (g_tileCount <= 0) return;
    int idx = g_tileSel;
    for (int i = idx; i + 1 < g_tileCount; i++)
        g_tileFunc[i] = g_tileFunc[i + 1];
    g_tileCount--;
    if (g_tileSel >= g_tileCount && g_tileSel > 0) g_tileSel--;
    TilesSaveIni();
    TilesRefresh();
    ApplyAppearanceLayout();
    SetStatus(T(L"Плитка убрана"));
    Log("tile removed idx=%d count=%d", idx, g_tileCount);
}
static void TileEditToggle() {
    g_tilesEditing = !g_tilesEditing;
    TilesRefresh();
    ApplyAppearanceLayout();
    SetStatus(g_tilesEditing
        ? T(L"Плитки: выбери плитку, стрелки меняют её функцию, «Убрать» удаляет")
        : T(L"Плитки сохранены"));
    Log("tiles editing=%d count=%d", g_tilesEditing ? 1 : 0,
        g_tileCount);
}

// v2.4.7: auto-configure LunaControl itself to the defaults
// from the user's screenshots (2026-12-28): one press puts the
// main functions into a known state, fixing accidental toggles.
// Every step logs its result; a failed hardware step (controller
// away) is counted and named in the final status, the cycle
// continues. Idempotent. Bluetooth and Wi-Fi radios are NOT
// touched (user note: people may not use Bluetooth; turning
// Wi-Fi off would cut the connection). A timestamped backup of
// the ini files is taken first, and the new defaults are saved
// as the settings snapshot so they survive the next launch.
static void AutoSetupLunaControl() {
    Log("autosetup start (v2.4.7 screenshot defaults)");
    int failed = 0;
    auto step = [&](const char* name, bool ok) {
        Log("autosetup step %s ok=%d", name, ok ? 1 : 0);
        if (!ok) failed++;
    };
    // 0. Recoverable backup of current ini files first.
    BackupSettings();
    Log("autosetup step backup done");
    // 1. Autostart on: Run entry + clear Task Manager disable.
    bool asOk = SetAutostart(true);
    if (g_hAutostart)
        SendMessageW(g_hAutostart, BM_SETCHECK,
                     asOk ? BST_CHECKED : BST_UNCHECKED, 0);
    step("autostart", asOk);
    // 2. FPS limit off (global RTSS profile). RTSS is optional
    //    since v2.5.7: auto-setup neither checks nor installs it,
    //    and its absence is not a failed step.
    if (RtssInstallDir().empty()) {
        Log("autosetup step fps-limit-off skipped (RTSS not installed)");
        step("fps-limit-off", true);
    } else {
        ApplyFpsLimit(0);
        step("fps-limit-off", g_fpsLimit == 0);
    }
    // 3. Overlay off, alerts on, battery time on, layout top,
    //    font 16. Direct cfg write: OvSetLayout(0) would enable.
    {
        AcquireSRWLockExclusive(&g_ovLock);
        g_ov.enabled = false;
        g_ov.frameSource = 0; // v2.5.1 built-in ETW frames
        g_ov.alerts = true;
        g_ov.batTime = true;
        g_ov.layout = 0;
        g_ov.classicLayout = 0; // v2.6.6
        g_ov.style = 0; // v2.6.5 classic default
        g_ov.fontSize = 16;
        ReleaseSRWLockExclusive(&g_ovLock);
        OvApplyState("autosetup defaults");
    }
    step("overlay", true);
    // 4. Gamepad: vibration weak, stick light off
    //    (brightness 100, white, static), touchpad on,
    //    touchpad vibration weak.
    bool gpOk = GpApplyVib(1, false);
    g_gp.bright = 100; g_gp.r = g_gp.g = g_gp.b = 255; g_gp.lmode = 1;
    gpOk = GpApplyLightOn(false) && gpOk;
    gpOk = GpApplyTouch(true) && gpOk;
    gpOk = GpApplyTpVib(2) && gpOk;
    step("gamepad", gpOk);
    // 5. Remap Y1/Y2/Y3/M2/M3 back to default. Ini is set even
    //    if the controller is away; the write result is logged.
    {
        bool ok = true;
        for (int i = 0; i < 5; i++) {
            ok = GpWriteRemap(i, 0) && ok;
            g_gp.remap[i] = 0;
        }
        RemapSaveIni();
        RemapSyncLabels();
        step("remap-default", ok);
    }
    // 6. Legion buttons: L panel, R keyboard, L long overlay,
    //    R long nothing.
    g_gp.legion[0] = 1; g_gp.legion[1] = 5;
    g_gp.legionLong[0] = 2; g_gp.legionLong[1] = 0;
    IniSetInt("legion", "l", 1); IniSetInt("legion", "r", 5);
    IniSetInt("legion", "l_long", 2); IniSetInt("legion", "r_long", 0);
    LegionSyncLabels();
    step("legion-buttons", true);
    // 7. Macros empty (backup above keeps the old ones).
    for (int i = 0; i < MACRO_COUNT; i++) g_macros[i].clear();
    MacroSaveIni();
    MacroSyncUi();
    step("macros-empty", true);
    // 8. Stick cursor off, right stick, sens 70/70,
    //     dead zone 12%, no activation button, hold, 0.3 s,
    //     LT/RT clicks LT=left RT=right (v2.6.4).
    g_sc.enabled = 0; g_sc.stick = 1;
    g_sc.sensX = 70; g_sc.sensY = 70; g_sc.deadzone = 12;
    g_sc.actBtn = 0; g_sc.actMode = 0; g_sc.actDelay = 3;
    g_sc.clicks = 1;
    StickCursorSaveIni();
    StickCursorSyncUi();
    step("stick-cursor", true);
    // 10. Stick deadzones 4%/4%.
    {
        bool ok = GpApplyDeadzone(true, 4);
        ok = GpApplyDeadzone(false, 4) && ok;
        if (!ok) { g_gp.dzL = 4; g_gp.dzR = 4; GpSaveIni(); }
        step("deadzones", ok);
    }
    // 11. Auto profile off, bindings cleared.
    g_autoEnabled = false;
    g_autoBind.clear();
    g_autoActiveExe.clear(); g_autoActivePid = 0; g_autoActiveSlot = -1;
    AutoSaveIni();
    RefreshAutoProfileUi();
    step("autoprofile-off", true);
    // 12. Session recording off.
    SessSetEnabled(false);
    step("sessions-off", !g_sessEnabled);
    // 13. Charge limit 80% on.
    ApplyChargeLimit(true);
    step("charge-limit-80", ReadChargeLimit() == 1);
    // 14. Bluetooth and Wi-Fi radios: not touched by design.
    Log("autosetup step radios untouched (bluetooth/wifi)");
    // 15. CPU Boost off.
    {
        bool ok = WritePowerSetting(GUID_BOOST, 0, "PERFBOOSTMODE");
        DWORD back = 0xFFFFFFFF; ReadPowerSetting(GUID_BOOST, &back);
        if (g_hBoost)
            SendMessageW(g_hBoost, BM_SETCHECK,
                         back ? BST_CHECKED : BST_UNCHECKED, 0);
        step("cpu-boost-off", ok && back == 0);
    }
    // 16. Update check on startup off.
    {
        std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
        WritePrivateProfileStringW(L"update", L"check_on_startup",
                                   L"0", ini.c_str());
        if (g_hUpdateAuto)
            SendMessageW(g_hUpdateAuto, BM_SETCHECK, BST_UNCHECKED, 0);
        step("update-check-off", true);
    }
    // 16b. Tiles back to the default set (v2.4.8).
    TilesResetDefaults();
    step("tiles-default", g_tileCount == 6);
    // 17. Snapshot the new defaults for the next launch.
    SaveSettings();
    Log("autosetup step settings snapshot saved");
    // v2.5.7: no RTSS check or install here. Sensors and
    // frames are built-in; RTSS is installed/started from the
    // FPS limit section only when the user asks for it.
    RefreshAllPanelUi("autosetup");
    Log("autosetup done failed=%d", failed);
    if (failed > 0) {
        wchar_t b[256];
        swprintf(b, 256,
                 T(L"Автонастройка: готово, но шагов с ошибкой: %d — см. лог"),
                 failed);
        SetStatus(b);
    } else {
        SetStatus(T(L"Автонастройка: основные функции приведены к значениям по умолчанию"));
    }
}
static HWND MkStatic(HWND parent, const wchar_t* text, int x, int y, int w, int h,
                     HFONT font, DWORD style = 0) {
    HWND c = CreateWindowExW(0, L"STATIC", T(text), WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | style,
                             x, y, w, h, parent, nullptr, GetModuleHandleW(nullptr), nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)font, TRUE);
    RegisterLabel(c, text);
    return c;
}
static HWND MkButton(HWND parent, const wchar_t* text, int id, int x, int y, int w, int h) {
    HWND c = CreateWindowExW(0, L"BUTTON", T(text),
                             WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | BS_OWNERDRAW | WS_TABSTOP,
                             x, y, w, h, parent, (HMENU)(INT_PTR)id,
                             GetModuleHandleW(nullptr), nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE);
    RegisterLabel(c, text);
    return c;
}
// Test fix 2027-01-01: sliders painted as black rectangles
// when the palette background went near-white (#FDFDFD) at 60%
// panel transparency. Root cause: the native trackbar caches
// the background brush it receives from WM_CTLCOLORSTATIC;
// every palette step creates a new g_brBg and deletes the old
// one after repaint, so the cached handle dangles and the
// control fills its whole rect with a deleted brush (black).
// Same family as the v2.8.0 stale-brush slider after palette
// reset. Fix in two layers:
//   1. WM_CTLCOLOR* handlers return the stock DC_BRUSH with
//      SetDCBrushColor(COL_BG): no brush object to cache or
//      delete, color is always the current theme background.
//   2. Every slider paints itself here: background exactly
//      COL_BG (keys out under panel transparency, plate shows
//      through), channel COL_BORDER with COL_ACCENT fill,
//      thumb COL_TEXT. Native input handling is untouched --
//      only WM_PAINT/WM_ERASEBKGND/WM_PRINTCLIENT are ours.
static void DrawSlider(HWND hwnd, HDC dc) {
    RECT rc; GetClientRect(hwnd, &rc);
    HBRUSH bg = CreateSolidBrush(COL_BG);
    FillRect(dc, &rc, bg);
    DeleteObject(bg);
    bool enabled = IsWindowEnabled(hwnd) != FALSE;
    // Own geometry, not TBM_GETCHANNELRECT: the native channel
    // rect is inset by the thumb and read as a half-cut track
    // on the width/transparency sliders (2027-01-01). Track
    // spans the whole control; thumb centre maps the value.
    int lo = (int)SendMessageW(hwnd, TBM_GETRANGEMIN, 0, 0);
    int hi = (int)SendMessageW(hwnd, TBM_GETRANGEMAX, 0, 0);
    int pos = (int)SendMessageW(hwnd, TBM_GETPOS, 0, 0);
    if (pos < lo) pos = lo;
    if (pos > hi) pos = hi;
    const int thumbW = 14, thumbH = 26;
    int trackL = rc.left + thumbW / 2 + 1;
    int trackR = rc.right - thumbW / 2 - 1;
    if (trackR < trackL) trackR = trackL;
    int cx = hi > lo ? trackL + (trackR - trackL) * (pos - lo) / (hi - lo)
                     : trackL;
    int cy = (rc.top + rc.bottom) / 2;
    RECT th{cx - thumbW / 2, cy - thumbH / 2,
            cx + thumbW / 2, cy + thumbH / 2};
    RECT track{trackL, cy - 3, trackR, cy + 3};
    HBRUSH trackBr = CreateSolidBrush(enabled ? COL_BORDER : COL_MUTED);
    FillRect(dc, &track, trackBr);
    DeleteObject(trackBr);
    if (enabled) {
        RECT fill{track.left, track.top, cx, track.bottom};
        if (fill.right > fill.left) {
            HBRUSH fillBr = CreateSolidBrush(COL_ACCENT);
            FillRect(dc, &fill, fillBr);
            DeleteObject(fillBr);
        }
    }
    HBRUSH thumbBr = CreateSolidBrush(enabled ? COL_TEXT : COL_MUTED);
    HPEN thumbPen = CreatePen(PS_SOLID, 1, COL_BORDER);
    HGDIOBJ oldBr = SelectObject(dc, thumbBr);
    HGDIOBJ oldPen = SelectObject(dc, thumbPen);
    RoundRect(dc, th.left, th.top, th.right, th.bottom, 6, 6);
    SelectObject(dc, oldBr); SelectObject(dc, oldPen);
    DeleteObject(thumbBr); DeleteObject(thumbPen);
    if (GetFocus() == hwnd) {
        // Solid accent frame, not DrawFocusRect: the dotted
        // XOR rect left dots behind on repaint (2027-01-01).
        RECT fr = rc; InflateRect(&fr, -1, -1);
        HPEN focusPen = CreatePen(PS_SOLID, 1, COL_ACCENT);
        HGDIOBJ oldFocusPen = SelectObject(dc, focusPen);
        HGDIOBJ oldFocusBr = SelectObject(dc, GetStockObject(NULL_BRUSH));
        RoundRect(dc, fr.left, fr.top, fr.right, fr.bottom, 8, 8);
        SelectObject(dc, oldFocusBr);
        SelectObject(dc, oldFocusPen);
        DeleteObject(focusPen);
    }
}
static void InvalidateSliderFull(HWND hwnd) {
    // Whole control plus a margin of parent background: the
    // native trackbar invalidates only thumb/channel pieces,
    // which left dots and stripes of the old thumb position
    // and focus rect under custom paint + color-key.
    InvalidateRect(hwnd, nullptr, TRUE);
    HWND parent = GetParent(hwnd);
    if (parent) {
        RECT r; GetWindowRect(hwnd, &r);
        POINT tl{r.left, r.top}, br{r.right, r.bottom};
        ScreenToClient(parent, &tl);
        ScreenToClient(parent, &br);
        RECT pr{tl.x - 2, tl.y - 2, br.x + 2, br.y + 2};
        InvalidateRect(parent, &pr, TRUE);
    }
}
static LRESULT CALLBACK SliderPaintProc(HWND hwnd, UINT msg,
                                        WPARAM wp, LPARAM lp,
                                        UINT_PTR, DWORD_PTR) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1; // DrawSlider fills the whole rect
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            // Paint the whole control, not only the native
            // update pieces, or old thumb/focus pixels outside
            // the clip survive as dots and stripes.
            SelectClipRgn(dc, nullptr);
            DrawSlider(hwnd, dc);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_PRINTCLIENT:
            DrawSlider(hwnd, (HDC)wp);
            return 0;
        case WM_NCDESTROY:
            RemoveWindowSubclass(hwnd, SliderPaintProc, 1);
            break;
    }
    LRESULT r = DefSubclassProc(hwnd, msg, wp, lp);
    switch (msg) {
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_MOUSEMOVE:
        case WM_MOUSEWHEEL:
        case WM_KEYDOWN:
        case WM_KEYUP:
        case WM_SETFOCUS:
        case WM_KILLFOCUS:
        case WM_ENABLE:
        case WM_THEMECHANGED:
        case WM_SYSCOLORCHANGE:
        case TBM_SETPOS:
        case TBM_SETRANGE:
            InvalidateSliderFull(hwnd);
            break;
        default:
            break;
    }
    return r;
}
static HWND MkSlider(HWND parent, int id, int x, int y, int w, int lo, int hi, int val,
                     int h = 36) {
    HWND c = CreateWindowExW(0, TRACKBAR_CLASSW, nullptr,
                             WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | TBS_HORZ | TBS_NOTICKS | WS_TABSTOP,
                             x, y, w, h, parent, (HMENU)(INT_PTR)id,
                             GetModuleHandleW(nullptr), nullptr);
    SendMessageW(c, TBM_SETRANGE, TRUE, MAKELPARAM(lo, hi));
    SendMessageW(c, TBM_SETPOS, TRUE, val);
    SendMessageW(c, TBM_SETPAGESIZE, 0, 1);
    SetWindowSubclass(c, SliderPaintProc, 1, 0);
    static bool logged = false;
    if (!logged) {
        logged = true;
        Log("sliders: custom paint (bg=theme key, no cached brush)");
    }
    return c;
}
static HWND MkCheck(HWND parent, const wchar_t* text, int id, int x, int y, int w) {
    HWND c = CreateWindowExW(0, L"BUTTON", T(text),
                             WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | BS_AUTOCHECKBOX | WS_TABSTOP,
                             x, y, w, 36, parent, (HMENU)(INT_PTR)id,
                             GetModuleHandleW(nullptr), nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE);
    RegisterLabel(c, text);
    return c;
}

// ---------- scrolling ----------
static void UpdateScrollBar() {
    // v1.8.4: scrollbar hidden permanently (no WS_VSCROLL).
    // Scroll state lives in g_scrollPos/g_contentH/g_viewH and is
    // driven by mouse wheel, touch swipe and gamepad autoscroll.
    // Kept as a no-op so all existing call sites stay valid and
    // no layout shift can occur when content becomes scrollable.
}
static void ScrollTo(int pos) {
    int maxPos = g_contentH - g_viewH;
    if (maxPos < 0) maxPos = 0;
    if (pos < 0) pos = 0;
    if (pos > maxPos) pos = maxPos;
    // v2.4.10: log only the transition into an edge, no spam.
    static int lastEdge = -1; // 0 = top, 1 = bottom, -1 = neither
    int edge = (pos == 0) ? 0 : (maxPos > 0 && pos == maxPos) ? 1 : -1;
    if (edge != lastEdge) {
        if (edge == 0) Log("scroll reached top pos=0 max=%d", maxPos);
        else if (edge == 1) Log("scroll reached bottom pos=%d max=%d", pos, maxPos);
        lastEdge = edge;
    }
    g_scrollPos = pos;
    if (g_hCanvas && g_hContent) {
        RECT rc; GetClientRect(g_hContent, &rc);
        // Canvas moves inside the clipped viewport; header/footer are
        // siblings of the viewport and can never be painted over.
        SetWindowPos(g_hCanvas, nullptr, 0, -g_scrollPos,
                     rc.right, g_contentH,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS);
        // No RDW_ERASE / RDW_UPDATENOW: erase+sync paint on every wheel
        // notch flashed controls light (v0.2.1). Invalidate only; paints
        // coalesce and WS_EX_COMPOSITED double-buffers the tree.
        RedrawWindow(g_hContent, nullptr, nullptr,
                     RDW_INVALIDATE | RDW_ALLCHILDREN);
    }
    UpdateScrollBar();
}
static void ScrollBy(int delta) { ScrollTo(g_scrollPos + delta); }

// Coalesced scrolling: wheel and touch drag all
// funnel through RequestScroll; the actual move happens at most once
// per 8 ms timer tick with the latest position. Applying every raw
// SB_THUMBTRACK / pointer update synchronously caused slight background
// distortion while dragging the scrollbar (v0.2.3 feedback).
static int g_pendingScroll = -1;
static bool g_scrollTimerOn = false;
static void RequestScroll(int pos) {
    // v2.4.10 ROOT CAUSE of "cannot scroll back to the top": wheel-up
    // and swipe-down compute a negative target near the top (e.g.
    // scrollPos 55 - notch 60 = -5), and FlushPendingScroll treated
    // any negative pending value as "nothing pending" (the -1
    // sentinel), so the move to 0 was silently dropped and the panel
    // stayed stuck a few dozen px below the top, first section
    // header clipped. With everything collapsed scrollMax is 0 and
    // layout clamping hid it. Clamp the target here, centrally, so
    // wheel, swipe and scrollbar all land exactly on 0 / maxPos.
    int maxPos = g_contentH - g_viewH;
    if (maxPos < 0) maxPos = 0;
    if (pos < 0) pos = 0;
    if (pos > maxPos) pos = maxPos;
    g_pendingScroll = pos;
    if (!g_scrollTimerOn && g_hwnd) {
        SetTimer(g_hwnd, 2, 8, nullptr);
        g_scrollTimerOn = true;
    }
}
static void FlushPendingScroll() {
    if (g_pendingScroll >= 0) {
        int pos = g_pendingScroll;
        g_pendingScroll = -1;
        ScrollTo(pos);
    }
}


// v2.4.9: mouse wheel over the panel, regardless of focus.
// WM_MOUSEWHEEL is delivered to the focus window, not the window
// under the cursor: after a tile action (snip, keyboard) or a game
// taking focus back, the topmost panel stayed visible but wheel
// notches never reached its message queue, while touch swipe kept
// working (v2.4.8 feedback). A low-level hook sees the wheel first
// and scrolls by cursor position; swallowing it also prevents the
// message-loop intercept below from scrolling a second time. That
// intercept stays as fallback if the hook cannot be installed.
// Injected wheel (macro playback) and wheel over a slider pass
// through untouched, as before.
static HHOOK g_wheelHook = nullptr;
static LRESULT CALLBACK WheelHookProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION && wp == WM_MOUSEWHEEL && g_hwnd &&
        IsWindowVisible(g_hwnd)) {
        MSLLHOOKSTRUCT* m = (MSLLHOOKSTRUCT*)lp;
        if (!(m->flags & LLMHF_INJECTED)) {
            RECT rc{};
            if (GetWindowRect(g_hwnd, &rc) && PtInRect(&rc, m->pt)) {
                HWND under = WindowFromPoint(m->pt);
                wchar_t cls[64] = {};
                if (under) GetClassNameW(under, cls, 64);
                // Only when the panel itself is under the cursor,
                // not another window floating above it (snip UI).
                if (under && (under == g_hwnd || IsChild(g_hwnd, under)) &&
                    wcscmp(cls, TRACKBAR_CLASSW) != 0) {
                    int delta = (short)HIWORD(m->mouseData);
                    static int wheelLogCount = 0;
                    if (wheelLogCount < 3 || (wheelLogCount % 50) == 0)
                        Log("wheel scroll (hook) delta=%d focusOnPanel=%d",
                            delta,
                            (GetForegroundWindow() == g_hwnd) ? 1 : 0);
                    wheelLogCount++;
                    RequestScroll((g_pendingScroll >= 0 ? g_pendingScroll
                                                        : g_scrollPos)
                                  - delta / 2);
                    return 1; // swallow: panel consumed the notch
                }
            }
        }
    }
    return CallNextHookEx(g_wheelHook, code, wp, lp);
}
static void WheelHookInstall() {
    if (!g_wheelHook) {
        g_wheelHook = SetWindowsHookExW(WH_MOUSE_LL, WheelHookProc,
                                        GetModuleHandleW(nullptr), 0);
        Log("wheel hook install ok=%d err=%lu", g_wheelHook ? 1 : 0,
            g_wheelHook ? 0 : GetLastError());
    }
}

// Touch/pen drag scrolling. Pointer messages that land on interactive
// controls (buttons, sliders, checkboxes) go to those
// controls and are never seen here, so they keep working by touch.
// Static labels have no SS_NOTIFY, so hit-testing passes through them
// to the canvas/viewport and drags starting on labels or empty
// background reach this handler. Mouse pointers are left untouched.
static UINT32 g_touchId = 0;
static bool g_touchActive = false, g_touchDragging = false;
static int g_touchStartY = 0, g_touchStartScroll = 0;
static bool HandleTouchPointer(UINT msg, WPARAM wp, LPARAM lp) {
    UINT32 id = GET_POINTERID_WPARAM(wp);
    POINTER_INPUT_TYPE type = PT_POINTER;
    if (!GetPointerType(id, &type)) return false;
    if (type != PT_TOUCH && type != PT_PEN) return false;
    int y = GET_Y_LPARAM(lp); // WM_POINTER lParam is in screen coords
    switch (msg) {
        case WM_POINTERDOWN:
            if (g_touchActive) return true; // ignore extra fingers
            g_touchActive = true;
            g_touchDragging = false;
            g_touchId = id;
            g_touchStartY = y;
            g_touchStartScroll = g_scrollPos;
            return true;
        case WM_POINTERUPDATE:
            if (!g_touchActive || id != g_touchId) return true;
            if (!g_touchDragging && abs(y - g_touchStartY) > 8)
                g_touchDragging = true; // threshold: taps stay taps
            if (g_touchDragging)
                RequestScroll(g_touchStartScroll - (y - g_touchStartY));
            return true;
        case WM_POINTERUP:
        case WM_POINTERCAPTURECHANGED:
            if (id == g_touchId) {
                g_touchActive = false;
                g_touchDragging = false;
                FlushPendingScroll();
            }
            return true;
    }
    return false;
}

// Content child window: forwards control notifications to the panel.
static LRESULT CALLBACK ContentProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_POINTERDOWN:
        case WM_POINTERUPDATE:
        case WM_POINTERUP:
        case WM_POINTERCAPTURECHANGED:
            // Touch/pen drag scroll; returning 0 prevents promotion to
            // mouse messages. Mouse pointers fall through to default.
            if (HandleTouchPointer(msg, wp, lp)) return 0;
            break;
        case WM_COMMAND:
        case WM_HSCROLL:
            // Controls live on the canvas, so their notifications land
            // here, but all handlers are in the main WndProc. Forward.
            // (v0.3 bug: these were mistaken for WM_DISPLAYCHANGE, so
            // every control was dead and each slider move logged a
            // bogus "WM_DISPLAYCHANGE" with the control HWND as size.)
            return SendMessageW(g_hwnd, msg, wp, lp);
        case WM_DRAWITEM:
            return SendMessageW(g_hwnd, msg, wp, lp);
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN:
        case WM_CTLCOLOREDIT: {
            HDC dc = (HDC)wp;
            // v2.7.4 self-check signal reads red on any theme.
            if ((HWND)lp == g_hSelfWarn ||
                ((HWND)lp == g_hSelfCheckInfo &&
                 g_selfProblemCount > 0))
                SetTextColor(dc, RGB(230, 60, 60));
            else
                SetTextColor(dc, COL_TEXT);
            // Solid chip background. Hollow brush +
            // TRANSPARENT bk never erased old glyphs, so changing
            // value/status text overlapped into garbage, and the
            // trackbar thumb smeared. Solid theme bg repaints clean;
            // glass still shows between controls.
            SetBkMode(dc, OPAQUE);
            SetBkColor(dc, COL_BG);
            // Stock DC_BRUSH, never a deletable brush object:
            // controls cache the returned handle, and palette
            // changes delete the old g_brBg (black slider rects,
            // 2027-01-01). Color is set per paint, always current.
            SetDCBrushColor(dc, COL_BG);
            return (LRESULT)GetStockObject(DC_BRUSH);
        }
        case WM_ERASEBKGND: {
            RECT rc; GetClientRect(hwnd, &rc);
            FillRect((HDC)wp, &rc, PanelBgBrush());
            return 1;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            FillRect(dc, &ps.rcPaint, PanelBgBrush());
            // v1.8.2: section separator lines removed at user request.
            // v2.1.3: accent border = stick focus on rename field
            if (g_hProfNameEdit && g_navFocus == g_hProfNameEdit &&
                IsWindowVisible(g_hProfNameEdit)) {
                RECT r; GetWindowRect(g_hProfNameEdit, &r);
                POINT tl{r.left, r.top}; ScreenToClient(hwnd, &tl);
                RECT fr{tl.x - 3, tl.y - 3,
                        tl.x + (r.right - r.left) + 3,
                        tl.y + (r.bottom - r.top) + 3};
                HPEN pen = CreatePen(PS_SOLID, 3, COL_ACCENT);
                HGDIOBJ oldPen = SelectObject(dc, pen);
                HGDIOBJ oldBr = SelectObject(dc, GetStockObject(NULL_BRUSH));
                RoundRect(dc, fr.left, fr.top, fr.right, fr.bottom, 10, 10);
                SelectObject(dc, oldPen); SelectObject(dc, oldBr);
                DeleteObject(pen);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---- appearance: live width / theme / background transparency ----
// Base rects of every control are captured once after BuildLayout;
// relayout scales x/width proportionally into the content width
// (full width minus margins; the v1.1 right swipe margin was
// removed in v1.2 at the user's request). Header and footer scale
// the same way; the close button stays at the right edge.
struct BaseRect { HWND h; RECT r; bool canvas; int section = -1; bool headerRow = false; };
static std::vector<BaseRect> g_baseRects;
static int g_basePanelW = 440;
static void CaptureBaseRects(HWND hwnd) {
    g_baseContentH = g_contentH;
    g_baseViewTop = g_viewTop;
    g_baseRects.clear();
    (void)hwnd;
    g_basePanelW = g_panelWidth; // unscaled base (v1.7.2)
    auto addKids = [&](HWND parent, bool canvas) {
        for (HWND ch = GetWindow(parent, GW_CHILD); ch;
             ch = GetWindow(ch, GW_HWNDNEXT)) {
            if (ch == g_hContent) continue;
            RECT r; GetWindowRect(ch, &r);
            POINT tl{r.left, r.top};
            ScreenToClient(parent, &tl);
            RECT br{tl.x, tl.y, tl.x + (r.right - r.left),
                    tl.y + (r.bottom - r.top)};
            g_baseRects.push_back({ch, br, canvas});
        }
    };
    addKids(hwnd, false);
    if (g_hCanvas) addKids(g_hCanvas, true);
    // v1.8: section block heights + control->section assignment.
    for (size_t i = 0; i < g_sections.size(); i++) {
        // v1.8.3: heights measured from headerTop; the old 12px
        // separator field above each header is NOT part of the
        // packed height, so collapsed strips pack with no gaps.
        int nextTop = (i + 1 < g_sections.size())
            ? g_sections[i + 1].headerTop - 12 : g_baseContentH;
        g_sections[i].expandedH = nextTop - g_sections[i].headerTop;
        g_sections[i].collapsedH =
            (g_sections[i].headerBottom - g_sections[i].headerTop) + 6;
    }
    for (auto& b : g_baseRects) {
        if (!b.canvas) continue;
        for (size_t i = 0; i < g_sections.size(); i++) {
            int nextTop = (i + 1 < g_sections.size())
                ? g_sections[i + 1].blockTop : INT_MAX;
            if (b.r.top >= g_sections[i].blockTop && b.r.top < nextTop) {
                b.section = (int)i;
                b.headerRow = (b.h == g_sections[i].header ||
                               b.h == g_sections[i].arrow);
                break;
            }
        }
    }
    Log("sections captured=%d", (int)g_sections.size());
    Log("appearance base rects captured=%d baseW=%d",
        (int)g_baseRects.size(), g_basePanelW);
}
static void ApplyAppearanceLayout() {
    if (!g_hwnd || g_baseRects.empty()) return;
    const int M = 16;
    double fs = PanelScaleF(); // fixed 1.05 (v1.8)
    // v1.8.1: enforce docked width. Window must be exactly
    // widthSetting*1.05 anchored to the right work-area edge;
    // if anything resized it (display change, DPI, stale state),
    // re-dock before laying out so kx can never blow up.
    static bool redocking = false;
    RECT work = PanelWorkArea(); // v2.6.0 monitor, physical px
    int effW = EffectivePanelWidth();
    RECT wrc; GetClientRect(g_hwnd, &wrc);
    int clientW = wrc.right - wrc.left;
    RECT winRc; GetWindowRect(g_hwnd, &winRc);
    int winW = winRc.right - winRc.left;
    // v2.6.0 ROOT CAUSE of the half-off-screen panel: only the
    // WIDTH was checked here, never the position, and the
    // debounced WM_DISPLAYCHANGE handler skipped its re-dock
    // because the tile/section handler had already updated
    // g_curRes. Check the whole docked rect now.
    if (!redocking && (winW != effW || winRc.right != work.right ||
                       winRc.top != work.top ||
                       winRc.bottom - winRc.top != work.bottom - work.top)) {
        redocking = true;
        Log("layout: panel=%ld,%ld-%ld,%ld work=%ld,%ld-%ld,%ld effW=%d, re-dock right",
            winRc.left, winRc.top, winRc.right, winRc.bottom,
            work.left, work.top, work.right, work.bottom, effW);
        DockPanelRight("layout mismatch");
        redocking = false;
        GetClientRect(g_hwnd, &wrc);
        clientW = wrc.right - wrc.left;
    }
    int baseCW = g_basePanelW - 2 * M;
    int newCW = clientW - 2 * M;
    if (baseCW < 100) baseCW = 100;
    if (newCW < 200) newCW = 200;
    double kx = (double)newCW / (double)baseCW; // ~1.05 at rest
    // v1.8.1: deterministic cursor packing. Each section gets a
    // packed top; collapsed contributes ONLY header row height,
    // expanded header+items. No accumulated offsets, no gaps.
    // v2.4.4: Sessions section height fits its content. The
    // list/summary/recommendations fields shrink to their text
    // instead of reserving fixed empty fields (user screenshots).
    // v2.4.5: measure wrapped text height with the control's
    // real font at its real width (DrawText DT_CALCRECT),
    // not a chars-per-line estimate.
    auto sessTextH = [&](HWND h, int cap) {
        if (!h) return 24;
        int n = GetWindowTextLengthW(h);
        std::wstring t(n + 1, L'\0');
        if (n) GetWindowTextW(h, &t[0], n + 1);
        int baseW = 0;
        for (auto& b : g_baseRects)
            if (b.h == h) baseW = b.r.right - b.r.left;
        // v2.9.0 fix: the control is baseW*kx wide on screen;
        // multiplying by fs again measured text in a wider
        // box than it renders in, undercounted wrapped lines
        // and the selector overlapped the list (screenshot
        // 2026-12-31, long PoE session line).
        int widthPx = (int)(baseW * kx + 0.5);
        if (widthPx < 80) widthPx = 80;
        HDC dc = GetDC(h);
        HFONT font = (HFONT)SendMessageW(h, WM_GETFONT, 0, 0);
        HGDIOBJ oldFont = font ? SelectObject(dc, font) : nullptr;
        RECT rc{0, 0, widthPx, 0};
        DrawTextW(dc, t.c_str(), n, &rc,
                  DT_CALCRECT | DT_WORDBREAK | DT_LEFT | DT_NOPREFIX);
        if (oldFont) SelectObject(dc, oldFont);
        ReleaseDC(h, dc);
        int hh = (int)((rc.bottom - rc.top) / fs + 0.5) + 6;
        return hh < 24 ? 24 : (hh > cap ? cap : hh);
    };
    int sessListH = sessTextH(g_hSessList, 340); // v2.9.0: 5 sessions, each may wrap to 2-3 lines
    int sessSumH = sessTextH(g_hSessSummary, 600);
    int sessRecH = sessTextH(g_hSessRec, 900);
    // v2.7.5: self-check summary + per-error description fit
    // their wrapped text (base field 200 from v2.7.4). Cap
    // keeps a pathological detail from eating the panel; the
    // summary itself already points at lunacontrol.log and
    // the description lists at most 4 errors plus "and N more".
    int selfInfoH = sessTextH(g_hSelfCheckInfo, 640);
    int selfInfoD = selfInfoH - 200;
    int sessDList = sessListH - 110;
    int sessDSum = sessSumH - 220; // base field height
    int sessDRec = sessRecH - 330; // base field height
    auto baseTopOf = [&](HWND h) {
        for (auto& b : g_baseRects) if (b.h == h) return (int)b.r.top;
        return (int)INT_MAX;
    };
    // v2.4.5 ROOT CAUSE of overlap: shift threshold for the
    // list delta was the summary title, but the session
    // selector row sits between list and title and was not
    // shifted, while the title was -- they overlapped.
    // Shift everything from the first control below each
    // dynamic field.
    int selfInfoTop = baseTopOf(g_hSelfCheckInfo);
    int sessSelTop = baseTopOf(g_hSessPrevBtn);
    int sessRecTitleTop = baseTopOf(g_hSessRecTitle);
    int sessFolderTop = baseTopOf(g_hSessFolderBtn);
    std::vector<int> packedTop(g_sections.size(), 0);
    int cursor = g_sections.empty() ? 2 : g_sections[0].headerTop;
    for (size_t i = 0; i < g_sections.size(); i++) {
        packedTop[i] = cursor;
        int visH = g_sections[i].expanded ? g_sections[i].expandedH
                                          : g_sections[i].collapsedH;
        if (g_sections[i].expanded && i == 10) // sessions (v2.4.8: tiles first)
            visH += sessDList + sessDSum + sessDRec;
        if (g_sections[i].expanded && i == 0) // tiles (v2.4.8)
            visH += TilesLayoutDelta();
        if (g_sections[i].expanded && i == 9) // v2.8.0 profiles
            visH += (g_profileVisible - PROFILE_COUNT) * 78;
        if (g_sections[i].expanded && i == 12) // advanced (v2.7.5)
            visH += selfInfoD;
        cursor += visH;
        if (g_sections[i].arrow)
            SetWindowTextW(g_sections[i].arrow,
                           g_sections[i].expanded ? L"\u25be" : L"\u25b8");
    }
    g_contentH = (int)((cursor + 10) * fs + 0.5);
    g_viewTop = (int)(g_baseViewTop * fs + 0.5);
    g_bottomH = (int)(108 * fs + 0.5); // v2.2.6
    {
        RECT rc; GetClientRect(g_hwnd, &rc);
        g_viewH = rc.bottom - g_viewTop - g_bottomH;
        if (g_viewH < 100) g_viewH = 100;
        if (g_hContent)
            SetWindowPos(g_hContent, nullptr, 0, g_viewTop,
                         rc.right, g_viewH,
                         SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS);
    }
    {
        static int lastLogKey = -1;
        int scrollMax = g_contentH - g_viewH; if (scrollMax < 0) scrollMax = 0;
        int key = effW * 100000 + g_contentH * 10 + scrollMax;
        if (key != lastLogKey) { lastLogKey = key;
            Log("layout effW=%d clientW=%d kx=%.3f fs=%.2f contentH=%d viewportH=%d scrollMax=%d sections=%d",
                effW, clientW, kx, fs, g_contentH, g_viewH, scrollMax,
                (int)g_sections.size()); }
    }
    // v1.8.3 ROOT CAUSE of frozen positions/gaps/no-scroll:
    // BeginDeferWindowPos batch mixed controls from TWO parents
    // (panel header/footer + canvas). Win32 requires one parent
    // per batch; the batch silently failed, so packed positions
    // were never applied -- headers stayed at expanded-layout Y,
    // hidden items left empty fields, and packed contentH made
    // scrollMax ~0. Plain SetWindowPos per control always works.
    HDWP dwp = nullptr;
    for (auto& b : g_baseRects) {
        if (!IsWindow(b.h)) continue;
        int x = M + (int)((b.r.left - M) * kx);
        int w = (int)((b.r.right - b.r.left) * kx);
        if (w < 18) w = 18;
        if (GetDlgCtrlID(b.h) == IDC_CLOSE)
            x = clientW - M - w;
        int baseY = b.r.top;
        if (b.canvas && b.section >= 0 &&
            b.section < (int)g_sections.size())
            baseY = packedTop[b.section] +
                    (b.r.top - g_sections[b.section].headerTop);
        if (b.canvas && b.section == 0 &&
            b.r.top >= g_tilesAddRowTop) // tiles: rows above add/edit
            baseY += TilesLayoutDelta() + (g_tilesEditing ? 0 : 48);
        if (b.canvas && b.section == 9 && g_profilesAfterTop &&
            b.r.top >= g_profilesAfterTop) // v2.8.0
            baseY += (g_profileVisible - PROFILE_COUNT) * 78;
        if (b.canvas && b.section == 12 && b.r.top > selfInfoTop)
            baseY += selfInfoD; // v2.7.5 below self-check summary
        if (b.canvas && b.section == 10) { // sessions dynamic fit
            if (b.r.top >= sessFolderTop)
                baseY += sessDList + sessDSum + sessDRec;
            else if (b.r.top >= sessRecTitleTop)
                baseY += sessDList + sessDSum;
            else if (b.r.top >= sessSelTop)
                baseY += sessDList;
        }
        int y = (int)(baseY * fs + 0.5);
        bool vis = !(b.canvas && b.section >= 0 && !b.headerRow &&
                     !g_sections[b.section].expanded);
        // Test header style: cards XOR plain lines, never both.
        if (!b.canvas) {
            for (int i = 0; i < 6; i++)
                if (b.h == g_hHeaderCard[i] && g_headerStyle != 0)
                    vis = false;
            if (g_headerStyle == 0 &&
                (b.h == g_hModeLabel || b.h == g_hStats1 ||
                 b.h == g_hStats2))
                vis = false;
        }
        if (vis && b.canvas && b.section == 0) { // v2.4.8 tiles
            int tid = GetDlgCtrlID(b.h);
            if (tid >= IDC_TILE0 && tid < IDC_TILE0 + TILE_MAX &&
                tid - IDC_TILE0 >= g_tileCount) vis = false;
            if (!g_tilesEditing &&
                (b.h == g_hTilePrev || b.h == g_hTileNext ||
                 b.h == g_hTileRemove || b.h == g_hTileEditLabel))
                vis = false;
        }
        if (vis && b.canvas && b.section == 9) { // v2.8.0
            int cid = GetDlgCtrlID(b.h);
            for (int i = g_profileVisible; i < PROFILE_COUNT; i++)
                if (b.h == g_hProfInfo[i] || cid == IDC_PROF_APPLY0 + i ||
                    cid == IDC_PROF_SAVE0 + i || cid == IDC_PROF_DELETE0 + i)
                    vis = false;
        }
        ShowWindow(b.h, vis ? SW_SHOW : SW_HIDE);
        int h = (int)((b.r.bottom - b.r.top) * fs + 0.5);
        if (b.h == g_hSessList) h = (int)(sessListH * fs + 0.5);
        else if (b.h == g_hSessSummary) h = (int)(sessSumH * fs + 0.5);
        else if (b.h == g_hSessRec) h = (int)(sessRecH * fs + 0.5);
        else if (b.h == g_hSelfCheckInfo)
            h = (int)(selfInfoH * fs + 0.5); // v2.7.5
        if (h < 14) h = 14;
        if (b.h == g_hHint || b.h == g_hStatus) {
            RECT rc; GetClientRect(g_hwnd, &rc);
            y = rc.bottom - (int)((b.h == g_hHint ? 104 : 78) * fs + 0.5); // v2.2.6
        }
        if (dwp)
            dwp = DeferWindowPos(dwp, b.h, nullptr, x, y, w, h,
                                 SWP_NOZORDER | SWP_NOACTIVATE |
                                 SWP_NOCOPYBITS);
        else
            SetWindowPos(b.h, nullptr, x, y, w, h,
                         SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS);
    }
    if (dwp) EndDeferWindowPos(dwp);
    {
        char buf[512]; int off = 0;
        off += snprintf(buf + off, sizeof(buf) - off, "packed tops:");
        for (size_t i = 0; i < g_sections.size() && off < 480; i++)
            off += snprintf(buf + off, sizeof(buf) - off, " %s=%d%s",
                            SECTION_KEYS[i], packedTop[i],
                            g_sections[i].expanded ? "*" : "");
        Log("tiles layout count=%d editing=%d delta=%d addRowTop=%d",
            g_tileCount, g_tilesEditing ? 1 : 0, TilesLayoutDelta(),
            g_tilesAddRowTop);
        Log("selfcheck layout infoH=%d delta=%d top=%d",
            selfInfoH, selfInfoD, selfInfoTop);
        Log("sessions layout listH=%d sumH=%d recH=%d selTop=%d recTitleTop=%d folderTop=%d",
            sessListH, sessSumH, sessRecH, sessSelTop,
            sessRecTitleTop, sessFolderTop);
        Log("%s contentH=%d viewportH=%d scrollMax=%d", buf,
            g_contentH, g_viewH,
            g_contentH > g_viewH ? g_contentH - g_viewH : 0);
    }
    ScrollTo(g_scrollPos); // clamps to new content height
    RedrawWindow(g_hwnd, nullptr, nullptr,
                 RDW_INVALIDATE | RDW_ALLCHILDREN);
}
// v1.4: panel was always opaque (acrylic depended on Windows
// transparency effects and kept causing rendering glitches).
// Test (kossmonavt feedback): optional background transparency.
// First attempt used whole-window LWA_ALPHA: the background was
// right but text and buttons went pale too (Alexander verdict
// 2027-01-01: background may be transparent, text must stay
// sharp). Per-pixel alpha via UpdateLayeredWindow cannot carry
// the panel's many child controls, so instead:
//   - the panel itself is layered with LWA_COLORKEY = COL_BG:
//     every pixel painted in the exact theme background color
//     (window/content/canvas erase, static and trackbar chips)
//     becomes transparent; glyphs, buttons, sliders and borders
//     keep their own colors and stay fully opaque. ClearType
//     edges blend toward COL_BG, a dark fringe that reads as an
//     outline over a light backdrop, not as faded text.
//   - a solid backplate window sits immediately behind the
//     panel with LWA_ALPHA, so the keyed-out background shows
//     as translucent theme color over whatever is behind.
// Readability fix (Alexander verdict 2027-01-01: at 60% over
// a white backdrop the plate was light gray, #A3A3A6
// effective, and white text washed out at ~2.1:1 contrast).
// The plate therefore does not follow the slider literally:
// its color is pushed away from the text color (toward black
// for light text, toward white for dark text on the light
// theme) by up to 75% at 60%, and its alpha follows a denser
// scale, alpha = 255 - 1.5 * pct (floor 165 at 60%, ~65%
// opaque, ~35% show-through). Dark theme over pure white:
// 30% -> plate #0F1014 alpha 210, effective ~#3A3B3E,
// contrast ~9.2:1; 45% -> #0A0B0E alpha 188, ~#4A4B4C,
// ~7.3:1; 60% -> #060608 alpha 165, ~#5E5E5F, ~5.6:1.
// The slider range stays 0..60 (user choice), readability
// is kept by the plate scale, not by cutting the range.
// Keyed pixels are click-through on the panel, so the backplate
// (NOACTIVATE, never takes focus) catches those clicks instead
// of the game and forwards wheel/touch scroll to the panel.
// 0% hides the backplate and removes the layered style again,
// restoring the exact pre-test rendering path.
static HBRUSH PanelBgBrush() { return g_brBg; }
static HWND g_hPanelPlate = nullptr;
static HBRUSH g_brPlate = nullptr; // readability-scaled plate
static COLORREF g_plateCol = RGB(24, 26, 32);
static LRESULT CALLBACK PanelPlateProc(HWND hwnd, UINT msg,
                                       WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ERASEBKGND: {
            RECT rc; GetClientRect(hwnd, &rc);
            FillRect((HDC)wp, &rc, g_brPlate ? g_brPlate : g_brBg);
            return 1;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            FillRect(dc, &ps.rcPaint, g_brPlate ? g_brPlate : g_brBg);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL:
            // Scroll starting over a keyed-out background gap
            // lands here; the panel owns scrolling.
            if (g_hwnd) return SendMessageW(g_hwnd, msg, wp, lp);
            return 0;
        case WM_POINTERDOWN:
        case WM_POINTERUPDATE:
        case WM_POINTERUP:
        case WM_POINTERCAPTURECHANGED:
            // Touch drag scroll over a background gap: forward
            // to the content window, same handler as on-panel.
            if (g_hContent)
                return SendMessageW(g_hContent, msg, wp, lp);
            return 0;
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE; // never steal focus from panel/game
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
static bool EnsurePanelPlate() {
    if (g_hPanelPlate && IsWindow(g_hPanelPlate)) return true;
    static bool registered = false;
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    if (!registered) {
        WNDCLASSW pc{};
        pc.lpfnWndProc = PanelPlateProc;
        pc.hInstance = hInst;
        pc.hbrBackground = g_brBg;
        pc.lpszClassName = L"LunaControlPanelPlate";
        if (!RegisterClassW(&pc) &&
            GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            return false;
        registered = true;
    }
    RECT rc; GetWindowRect(g_hwnd, &rc);
    g_hPanelPlate = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED |
        WS_EX_NOACTIVATE,
        L"LunaControlPanelPlate", L"", WS_POPUP,
        rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
        nullptr, nullptr, hInst, nullptr);
    return g_hPanelPlate != nullptr;
}
// Keep the backplate glued behind the panel: same rect, z-order
// immediately below it, visible exactly when the panel is and
// transparency is on. Called on show/hide, move/size and apply.
static void SyncPanelPlate(const char* why, int panelVisible) {
    if (!g_hPanelPlate || !g_hwnd) return;
    bool vis = panelVisible >= 0 ? panelVisible != 0
                                 : IsWindowVisible(g_hwnd) != FALSE;
    bool show = g_panelTransparency > 0 && vis;
    if (!show) {
        if (IsWindowVisible(g_hPanelPlate))
            ShowWindow(g_hPanelPlate, SW_HIDE);
        return;
    }
    RECT rc; GetWindowRect(g_hwnd, &rc);
    SetWindowPos(g_hPanelPlate, g_hwnd, rc.left, rc.top,
                 rc.right - rc.left, rc.bottom - rc.top,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    (void)why;
}
static void ApplyPanelTransparency(const char* why) {
    if (!g_hwnd) return;
    if (g_panelTransparency < 0) g_panelTransparency = 0;
    if (g_panelTransparency > 60) g_panelTransparency = 60;
    bool on = g_panelTransparency > 0;
    bool layered = on;
    // Readability scale (see comment above): denser alpha
    // than the literal slider, plate color pushed away from
    // the text color so light text stays readable on a white
    // backdrop and dark text on a black one.
    BYTE alpha = (BYTE)(255 - 3 * g_panelTransparency / 2);
    double textLum = 0.299 * GetRValue(COL_TEXT) +
                     0.587 * GetGValue(COL_TEXT) +
                     0.114 * GetBValue(COL_TEXT);
    COLORREF plateTarget = textLum > 128 ? RGB(0, 0, 0)
                                         : RGB(255, 255, 255);
    g_plateCol = MixCol(COL_BG, plateTarget,
                        0.75 * g_panelTransparency / 60.0);
    HBRUSH oldPlateBr = g_brPlate;
    g_brPlate = CreateSolidBrush(g_plateCol);
    BOOL ok = TRUE;
    if (on) ok = EnsurePanelPlate() ? TRUE : FALSE;
    LONG_PTR ex = GetWindowLongPtrW(g_hwnd, GWL_EXSTYLE);
    LONG_PTR nex = (ex | WS_EX_COMPOSITED);
    if (layered) nex |= WS_EX_LAYERED;
    else nex &= ~(LONG_PTR)WS_EX_LAYERED;
    if (nex != ex) {
        SetWindowLongPtrW(g_hwnd, GWL_EXSTYLE, nex);
        SetWindowPos(g_hwnd, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER |
                     SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
    if (on) {
        // Background pixels key out; text/controls stay opaque.
        // Re-applied on theme change too (COL_BG moves), via
        // ApplyPanelBackground -> here.
        ok = SetLayeredWindowAttributes(g_hwnd, COL_BG, 0,
                                        LWA_COLORKEY) && ok;
        if (g_hPanelPlate) {
            SetClassLongPtrW(g_hPanelPlate, GCLP_HBRBACKGROUND,
                             (LONG_PTR)g_brPlate);
            ok = SetLayeredWindowAttributes(g_hPanelPlate, 0,
                                            alpha, LWA_ALPHA) && ok;
            InvalidateRect(g_hPanelPlate, nullptr, TRUE);
        }
    }
    SyncPanelPlate(why);
    if (oldPlateBr) DeleteObject(oldPlateBr);
    Log("panel transparency -> %d%% path=%s plateAlpha=%d plate=#%02X%02X%02X key=#%02X%02X%02X ok=%d err=%lu (%s)",
        g_panelTransparency,
        on ? "colorkey-bg+alpha-backplate" : "opaque",
        (int)alpha,
        GetRValue(g_plateCol), GetGValue(g_plateCol),
        GetBValue(g_plateCol),
        GetRValue(COL_BG), GetGValue(COL_BG), GetBValue(COL_BG),
        ok ? 1 : 0, ok ? 0 : GetLastError(), why);
}
static void ApplyPanelBackground() {
    if (!g_hwnd) return;
    ApplyPanelTransparency("background");
    SetClassLongPtrW(g_hwnd, GCLP_HBRBACKGROUND, (LONG_PTR)g_brBg);
    if (g_hContent)
        SetClassLongPtrW(g_hContent, GCLP_HBRBACKGROUND, (LONG_PTR)g_brBg);
    if (g_hCanvas)
        SetClassLongPtrW(g_hCanvas, GCLP_HBRBACKGROUND, (LONG_PTR)g_brBg);
    RedrawWindow(g_hwnd, nullptr, nullptr,
                 RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_ERASE |
                 RDW_UPDATENOW);
}
// v2.8.0: trackbars keep the background brush they got from
// WM_CTLCOLORSTATIC and do not always repaint it on the panel-wide
// RDW_ALLCHILDREN pass, so after a palette reset the width slider
// stayed dark red on the restored dark panel (screenshot
// 2026-12-30). Force every visible trackbar to erase+repaint
// synchronously after a color change; it re-queries the parent
// for the current brush. Off-viewport sliders repaint on scroll.
static BOOL CALLBACK RepaintTrackbarCb(HWND h, LPARAM lp) {
    wchar_t cls[64] = {};
    if (!GetClassNameW(h, cls, 64) ||
        wcscmp(cls, TRACKBAR_CLASSW) != 0)
        return TRUE;
    // Every slider, not only visible ones: off-viewport
    // controls kept stale thumb/focus pixels and showed them
    // after scrolling (2027-01-01 dots/stripes).
    RedrawWindow(h, nullptr, nullptr,
                 RDW_INVALIDATE | RDW_ERASE | RDW_UPDATENOW);
    (*(int*)lp)++;
    return TRUE;
}
static void ForceTrackbarRepaint(bool logIt) {
    if (!g_hCanvas) return;
    int n = 0;
    EnumChildWindows(g_hCanvas, RepaintTrackbarCb, (LPARAM)&n);
    if (logIt)
        Log("theme trackbars repainted n=%d bg=#%02X%02X%02X text=#%02X%02X%02X paint=custom", n,
            GetRValue(COL_BG), GetGValue(COL_BG), GetBValue(COL_BG),
            GetRValue(COL_TEXT), GetGValue(COL_TEXT),
            GetBValue(COL_TEXT));
}
static void AppearanceSaveIni() {
    IniSetInt("panel", "width", g_panelWidth);
    IniSetInt("appearance", "theme", g_theme);
    IniSetInt("appearance", "custom_color", (int)g_customColor); // accent
    IniSetInt("appearance", "custom_bg", (int)g_customBg); // v2.8.0
    IniSetInt("appearance", "custom_btn", (int)g_customBtn);
    IniSetInt("appearance", "custom_text", (int)g_customText);
    IniSetInt("appearance", "start_screen", g_startScreen); // test
    IniSetInt("appearance", "panel_transparency", g_panelTransparency);
    IniSetInt("appearance", "header_style", g_headerStyle); // test
}
static void AppearanceSyncLabels() {
    wchar_t b[32];
    if (g_hAppWidth) {
        SendMessageW(g_hAppWidth, TBM_SETPOS, TRUE, g_panelWidth);
        swprintf(b, 32, L"%d", g_panelWidth);
        if (g_hAppWidthVal) { SetWindowTextW(g_hAppWidthVal, b); InvalidateRect(g_hAppWidthVal, nullptr, TRUE); }
    }
    for (int i = 0; i < THEME_COUNT; i++)
        if (g_hAppTheme[i]) InvalidateRect(g_hAppTheme[i], nullptr, TRUE);
    for (int i = 0; i < 2; i++) // test: start screen highlight
        if (g_hStartScreenBtn[i])
            InvalidateRect(g_hStartScreenBtn[i], nullptr, TRUE);
    for (int i = 0; i < 2; i++) // test: header style highlight
        if (g_hHeaderStyleBtn[i])
            InvalidateRect(g_hHeaderStyleBtn[i], nullptr, TRUE);
    if (g_hPanelTransp) {
        SendMessageW(g_hPanelTransp, TBM_SETPOS, TRUE,
                     g_panelTransparency);
        swprintf(b, 32, L"%d%%", g_panelTransparency);
        if (g_hPanelTranspVal) {
            SetWindowTextW(g_hPanelTranspVal, b);
            InvalidateRect(g_hPanelTranspVal, nullptr, TRUE);
        }
    }
}
static int EffectivePanelWidth() {
    RECT work = PanelWorkArea();
    int w = (int)(g_panelWidth * PanelScaleF() + 0.5);
    int maxW = (int)(work.right - work.left) - 8;
    if (w > maxW) w = maxW;
    if (w < 300) w = 300;
    return w;
}
// v2.6.0: the one place that docks the panel. Right edge flush
// with the monitor work area, full work height, whole panel
// visible at any resolution and any Windows scale (physical
// coordinates, per-monitor DPI aware v2). Readback-verified:
// if the window did not land exactly, one corrective shift.
static void DockPanelRight(const char* why) {
    if (!g_hwnd) return;
    static bool docking = false;
    if (docking) return;
    docking = true;
    RECT work = PanelWorkArea();
    int effW = EffectivePanelWidth();
    int x = (int)work.right - effW;
    if (x < work.left) x = (int)work.left;
    SetLastError(0);
    BOOL dockOk = SetWindowPos(g_hwnd, HWND_TOPMOST, x, work.top,
                               effW, work.bottom - work.top,
                               SWP_NOACTIVATE | SWP_NOCOPYBITS);
    DWORD dockErr = dockOk ? 0 : GetLastError();
    RECT rc; GetWindowRect(g_hwnd, &rc);
    if (rc.right != work.right || rc.left < work.left) {
        int nx = (int)(rc.left + (work.right - rc.right));
        if (nx < work.left) nx = (int)work.left;
        SetLastError(0);
        dockOk = SetWindowPos(g_hwnd, HWND_TOPMOST, nx, work.top,
                              effW, work.bottom - work.top,
                              SWP_NOACTIVATE | SWP_NOCOPYBITS);
        dockErr = dockOk ? 0 : GetLastError();
        GetWindowRect(g_hwnd, &rc);
    }
    UINT dpi = 96;
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32) {
        typedef UINT (WINAPI* GetDpiFn)(HWND);
        auto fn = (GetDpiFn)GetProcAddress(u32, "GetDpiForWindow");
        if (fn) dpi = fn(g_hwnd);
    }
    Log("dock panel (%s): work=%ld,%ld-%ld,%ld panel=%ld,%ld-%ld,%ld effW=%d dpi=%u scale=%u%% setWindowPosOk=%d err=%lu",
        why, work.left, work.top, work.right, work.bottom,
        rc.left, rc.top, rc.right, rc.bottom, effW, dpi,
        dpi * 100 / 96, dockOk ? 1 : 0, dockErr);
    docking = false;
}
static void ApplyPanelWidthLive() {
    DockPanelRight("panel width");
    // WM_SIZE fires and relayouts; also do it directly in case the
    // size did not change (margin-only change path uses this too).
    ApplyAppearanceLayout();
}
// v1.8: expand/collapse a section, persist, relayout, keep header in view.
static void ToggleSection(int idx) {
    if (idx < 0 || idx >= (int)g_sections.size()) return;
    g_sections[idx].expanded = !g_sections[idx].expanded;
    IniSetInt("sections", SECTION_KEYS[idx],
              g_sections[idx].expanded ? 1 : 0);
    Log("section %s -> %s", SECTION_KEYS[idx],
        g_sections[idx].expanded ? "expanded" : "collapsed");
    ApplyAppearanceLayout();
    if (g_sections[idx].header) {
        RECT r; GetWindowRect(g_sections[idx].header, &r);
        POINT tl{r.left, r.top}; ScreenToClient(g_hCanvas, &tl);
        if (tl.y < g_scrollPos + 4 ||
            tl.y > g_scrollPos + g_viewH - 48)
            ScrollTo(tl.y - 8);
    }
}
// Test (kossmonavt feedback): apply the chosen start screen
// when the panel opens. Tiles: tiles expanded as the first
// screen, every other section collapsed into the list below,
// scroll at top, nav focus on the first tile. Sections: the
// saved per-section states from ini, exactly as before. The
// tiles override is NOT written to the sections ini keys, so
// switching back to Sections restores the user's own layout.
static void ApplyStartScreen(const char* why) {
    if (g_sections.empty()) return;
    if (g_startScreen == 0) { // tiles
        for (size_t i = 0; i < g_sections.size(); i++)
            g_sections[i].expanded = (i == 0);
        ApplyAppearanceLayout();
        ScrollTo(0);
        if (g_hTile[0] && IsWindowVisible(g_hTile[0])) {
            HWND prev = g_navFocus;
            g_navFocus = g_hTile[0];
            if (prev && IsWindow(prev))
                InvalidateRect(prev, nullptr, TRUE);
            InvalidateRect(g_navFocus, nullptr, TRUE);
        }
        Log("start screen applied: tiles (%s)", why);
    } else { // sections, saved states
        for (size_t i = 0; i < g_sections.size() &&
                           i < (size_t)SECTION_COUNT; i++)
            g_sections[i].expanded =
                IniGetInt("sections", SECTION_KEYS[i],
                          g_sectionExpandedInit[i] ? 1 : 0) != 0;
        ApplyAppearanceLayout();
        Log("start screen applied: sections (%s)", why);
    }
}
// Test (kossmonavt feedback): header cards vs plain lines.
// Cards need a taller fixed header (two card rows), so the
// viewport top moves with the style; sections/scroll below
// only see a different viewport height, nothing else moves.
static void ApplyHeaderStyle(const char* why) {
    g_baseViewTop = g_headerStyle == 0 ? 174 : 138;
    ApplyAppearanceLayout();
    RefreshStats(); // card/plain values current at once
    Log("header style applied: %s viewTop=%d (%s)",
        g_headerStyle == 0 ? "cards" : "plain", g_viewTop, why);
}
static void ApplyThemeLive(int theme) {
    ApplyThemeColors(theme);
    // v2.8.0: keep the old brush alive until the synchronous
    // repaint below is done; controls may still hold its handle.
    HBRUSH oldBr = g_brBg;
    g_brBg = CreateSolidBrush(COL_BG);
    SetClassLongPtrW(g_hwnd, GCLP_HBRBACKGROUND, (LONG_PTR)g_brBg);
    if (g_hContent)
        SetClassLongPtrW(g_hContent, GCLP_HBRBACKGROUND,
                         (LONG_PTR)g_brBg);
    if (g_hCanvas)
        SetClassLongPtrW(g_hCanvas, GCLP_HBRBACKGROUND,
                         (LONG_PTR)g_brBg);
    AppearanceSaveIni();
    AppearanceSyncLabels();
    ApplyPanelBackground();
    ForceTrackbarRepaint(true); // v2.8.0: slider bg after reset
    if (oldBr) DeleteObject(oldBr);
    Log("appearance theme -> %d", g_theme);
}
// v2.8.0 point 8: full color palette instead of 10 themes.
// One "Палитра" button opens a window LEFT of the panel with an
// HSV square + hue bar; dragging recolors the panel live.
static HWND g_hPalette = nullptr;
static double g_palHue = 164, g_palSat = 0.99, g_palVal = 0.99;
static bool g_palDrag = false;
static int g_palTarget = 2; // v2.8.0: 0 bg 1 buttons 2 accent 3 text
static const wchar_t* PAL_TARGET_NAMES[4] = {L"Фон", L"Кнопки", L"Акцент", L"Текст"};
static COLORREF PaletteTargetColor() {
    return g_palTarget == 0 ? g_customBg : g_palTarget == 1 ? g_customBtn :
           g_palTarget == 3 ? g_customText : g_customColor;
}
static COLORREF HsvToRgb(double h, double s, double v) {
    while (h < 0) h += 360; while (h >= 360) h -= 360;
    double c = v * s, x = c * (1 - fabs(fmod(h / 60, 2) - 1)), m = v - c;
    double r = 0, g = 0, b = 0;
    if (h < 60) { r = c; g = x; } else if (h < 120) { r = x; g = c; }
    else if (h < 180) { g = c; b = x; } else if (h < 240) { g = x; b = c; }
    else if (h < 300) { r = x; b = c; } else { r = c; b = x; }
    return RGB((int)((r + m) * 255 + 0.5), (int)((g + m) * 255 + 0.5),
               (int)((b + m) * 255 + 0.5));
}
static void RgbToHsv(COLORREF col, double& h, double& s, double& v) {
    double r = GetRValue(col) / 255.0, g = GetGValue(col) / 255.0,
           b = GetBValue(col) / 255.0;
    double mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
    double mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
    v = mx; s = mx > 0 ? (mx - mn) / mx : 0;
    if (mx == mn) { h = 0; return; }
    double d = mx - mn;
    if (mx == r) h = 60 * fmod((g - b) / d, 6);
    else if (mx == g) h = 60 * ((b - r) / d + 2);
    else h = 60 * ((r - g) / d + 4);
    if (h < 0) h += 360;
}
static void ApplyCustomColorLive(COLORREF col, bool save) {
    if (g_theme != 10) { // start from colors currently on screen
        g_customBg = COL_BG; g_customBtn = COL_BTN;
        g_customText = COL_TEXT; g_customColor = COL_ACCENT;
    }
    if (g_palTarget == 0) g_customBg = col;
    else if (g_palTarget == 1) g_customBtn = col;
    else if (g_palTarget == 3) g_customText = col;
    else g_customColor = col;
    ApplyThemeColors(10);
    HBRUSH oldBr = g_brBg; // v2.8.0: delete after repaint
    g_brBg = CreateSolidBrush(COL_BG);
    if (save) AppearanceSaveIni();
    AppearanceSyncLabels();
    ApplyPanelBackground();
    ForceTrackbarRepaint(save); // v2.8.0: slider bg follows palette
    if (oldBr) DeleteObject(oldBr);
    if (g_hPalette) InvalidateRect(g_hPalette, nullptr, FALSE);
    Log("palette target=%d custom color #%02X%02X%02X save=%d",
        g_palTarget, GetRValue(col), GetGValue(col), GetBValue(col),
        save ? 1 : 0);
}
static const RECT PAL_SV = {16, 96, 344, 336};
static const RECT PAL_HUE = {16, 352, 344, 380};
static const RECT PAL_RESET = {188, 396, 344, 436};
static void PaletteResetDefault() {
    // Old dark theme colors, as in versions before the palette.
    g_customBg = RGB(24, 26, 32); g_customBtn = RGB(44, 48, 60);
    g_customColor = RGB(72, 150, 255); g_customText = RGB(232, 234, 240);
    ApplyThemeLive(0);
    RgbToHsv(PaletteTargetColor(), g_palHue, g_palSat, g_palVal);
    if (g_hPalette) InvalidateRect(g_hPalette, nullptr, FALSE);
    SetStatus(T(L"Цвет возвращён по умолчанию"));
    Log("palette reset to default colors theme=0");
}
static void PalettePick(HWND hwnd, int mx, int my, bool save) {
    bool changed = false;
    if (mx >= PAL_SV.left - 8 && mx <= PAL_SV.right + 8 &&
        my >= PAL_SV.top - 8 && my <= PAL_SV.bottom + 8) {
        g_palSat = (mx - PAL_SV.left) / (double)(PAL_SV.right - PAL_SV.left);
        g_palVal = 1 - (my - PAL_SV.top) / (double)(PAL_SV.bottom - PAL_SV.top);
        changed = true;
    } else if (mx >= PAL_HUE.left - 8 && mx <= PAL_HUE.right + 8 &&
               my >= PAL_HUE.top - 10 && my <= PAL_HUE.bottom + 10) {
        g_palHue = (mx - PAL_HUE.left) * 360.0 / (PAL_HUE.right - PAL_HUE.left);
        changed = true;
    }
    if (!changed) return;
    if (g_palSat < 0) g_palSat = 0; if (g_palSat > 1) g_palSat = 1;
    if (g_palVal < 0) g_palVal = 0; if (g_palVal > 1) g_palVal = 1;
    if (g_palHue < 0) g_palHue = 0; if (g_palHue > 359) g_palHue = 359;
    ApplyCustomColorLive(HsvToRgb(g_palHue, g_palSat, g_palVal), save);
    InvalidateRect(hwnd, nullptr, FALSE);
}
static LRESULT CALLBACK PaletteProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps; HDC dc = BeginPaint(hwnd, &ps);
            RECT rc; GetClientRect(hwnd, &rc);
            HBRUSH bg = CreateSolidBrush(COL_BG);
            FillRect(dc, &rc, bg); DeleteObject(bg);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, COL_TEXT);
            SelectObject(dc, g_fontSection);
            TextOutW(dc, 16, 12, T(L"Палитра"), (int)wcslen(T(L"Палитра")));
            // v2.8.0: element selector chips
            SelectObject(dc, g_fontBold);
            for (int i = 0; i < 4; i++) {
                RECT cr{16 + i * 82, 44, 16 + i * 82 + 80, 80};
                HBRUSH cb = CreateSolidBrush(i == g_palTarget ? COL_ACCENT : COL_BTN);
                FillRect(dc, &cr, cb); DeleteObject(cb);
                SetTextColor(dc, i == g_palTarget ? COL_ONACCENT : COL_TEXT);
                DrawTextW(dc, T(PAL_TARGET_NAMES[i]), -1, &cr,
                          DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            }
            SetTextColor(dc, COL_TEXT);
            // SV square via DIB (saturation x, value y)
            {
                int w = PAL_SV.right - PAL_SV.left, h = PAL_SV.bottom - PAL_SV.top;
                BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h;
                bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
                void* bits = nullptr;
                HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
                if (bmp && bits) {
                    DWORD* px = (DWORD*)bits;
                    for (int y = 0; y < h; y++)
                        for (int x = 0; x < w; x++) {
                            COLORREF c = HsvToRgb(g_palHue, x / (double)w, 1 - y / (double)h);
                            px[y * w + x] = RGB(GetBValue(c), GetGValue(c), GetRValue(c));
                        }
                    HDC mem = CreateCompatibleDC(dc);
                    HGDIOBJ old = SelectObject(mem, bmp);
                    BitBlt(dc, PAL_SV.left, PAL_SV.top, w, h, mem, 0, 0, SRCCOPY);
                    SelectObject(mem, old); DeleteDC(mem); DeleteObject(bmp);
                }
            }
            // hue bar
            for (int x = PAL_HUE.left; x < PAL_HUE.right; x++) {
                COLORREF c = HsvToRgb((x - PAL_HUE.left) * 360.0 /
                    (PAL_HUE.right - PAL_HUE.left), 1, 1);
                HBRUSH br = CreateSolidBrush(c);
                RECT r{x, PAL_HUE.top, x + 1, PAL_HUE.bottom};
                FillRect(dc, &r, br); DeleteObject(br);
            }
            // markers
            HPEN pen = CreatePen(PS_SOLID, 2, RGB(255,255,255));
            HGDIOBJ oldPen = SelectObject(dc, pen);
            HGDIOBJ oldBr = SelectObject(dc, GetStockObject(NULL_BRUSH));
            int mx = PAL_SV.left + (int)(g_palSat * (PAL_SV.right - PAL_SV.left));
            int my = PAL_SV.top + (int)((1 - g_palVal) * (PAL_SV.bottom - PAL_SV.top));
            Ellipse(dc, mx - 8, my - 8, mx + 8, my + 8);
            int hx = PAL_HUE.left + (int)(g_palHue / 360.0 * (PAL_HUE.right - PAL_HUE.left));
            Rectangle(dc, hx - 3, PAL_HUE.top - 3, hx + 3, PAL_HUE.bottom + 3);
            SelectObject(dc, oldPen); SelectObject(dc, oldBr); DeleteObject(pen);
            // preview + HEX
            COLORREF tc = PaletteTargetColor();
            HBRUSH sw = CreateSolidBrush(tc);
            RECT sr{16, 396, 76, 436}; FillRect(dc, &sr, sw); DeleteObject(sw);
            wchar_t b[64];
            swprintf(b, 64, L"#%02X%02X%02X", GetRValue(tc),
                     GetGValue(tc), GetBValue(tc));
            SelectObject(dc, g_fontBold); SetTextColor(dc, COL_TEXT);
            TextOutW(dc, 88, 406, b, (int)wcslen(b));
            {
                HBRUSH rb = CreateSolidBrush(COL_BTN);
                RECT rr = PAL_RESET; FillRect(dc, &rr, rb); DeleteObject(rb);
                DrawTextW(dc, T(L"Цвет по умолчанию"), -1, &rr,
                          DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_LBUTTONDOWN: {
            int mx = (short)LOWORD(lp), my = (short)HIWORD(lp);
            if (my >= 44 && my <= 80 && mx >= 16 && mx < 344) {
                g_palTarget = (mx - 16) / 82;
                if (g_palTarget > 3) g_palTarget = 3;
                if (g_theme != 10) {
                    g_customBg = COL_BG; g_customBtn = COL_BTN;
                    g_customText = COL_TEXT; g_customColor = COL_ACCENT;
                }
                RgbToHsv(PaletteTargetColor(), g_palHue, g_palSat, g_palVal);
                InvalidateRect(hwnd, nullptr, FALSE);
                Log("palette target -> %d", g_palTarget);
                return 0;
            }
            if (mx >= PAL_RESET.left && mx <= PAL_RESET.right &&
                my >= PAL_RESET.top && my <= PAL_RESET.bottom) {
                PaletteResetDefault();
                return 0;
            }
            g_palDrag = true; SetCapture(hwnd);
            PalettePick(hwnd, mx, my, false);
            return 0;
        }
        case WM_MOUSEMOVE:
            if (g_palDrag)
                PalettePick(hwnd, (short)LOWORD(lp), (short)HIWORD(lp), false);
            return 0;
        case WM_LBUTTONUP:
            if (g_palDrag) {
                g_palDrag = false; ReleaseCapture();
                PalettePick(hwnd, (short)LOWORD(lp), (short)HIWORD(lp), true);
                wchar_t b[64];
                COLORREF tc = PaletteTargetColor();
                swprintf(b, 64, T(L"Цвет %s: #%02X%02X%02X"),
                         T(PAL_TARGET_NAMES[g_palTarget]),
                         GetRValue(tc), GetGValue(tc), GetBValue(tc));
                SetStatus(b);
            }
            return 0;
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) ShowWindow(hwnd, SW_HIDE);
            return 0;
        case WM_CLOSE:
            ShowWindow(hwnd, SW_HIDE);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
static void TogglePaletteWindow() {
    if (g_hPalette && IsWindowVisible(g_hPalette)) {
        ShowWindow(g_hPalette, SW_HIDE);
        Log("palette window hidden");
        return;
    }
    if (g_theme != 10) {
        g_customBg = COL_BG; g_customBtn = COL_BTN;
        g_customText = COL_TEXT; g_customColor = COL_ACCENT;
    }
    RgbToHsv(PaletteTargetColor(), g_palHue, g_palSat, g_palVal);
    if (!g_hPalette) {
        WNDCLASSW wc{}; wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = PaletteProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"LunaControlPalette";
        RegisterClassW(&wc);
        g_hPalette = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
            L"LunaControlPalette", L"Палитра",
            WS_POPUP | WS_BORDER, 0, 0, 360, 468, g_hwnd, nullptr,
            GetModuleHandleW(nullptr), nullptr);
        Log("palette window created ok=%d err=%lu", g_hPalette ? 1 : 0,
            g_hPalette ? 0 : GetLastError());
        if (!g_hPalette) return;
    }
    RECT pr{}; GetWindowRect(g_hwnd, &pr);
    RECT work = PanelWorkArea();
    int x = (int)pr.left - 360 - 8; // left of the panel
    if (x < work.left) x = (int)work.left;
    int y = (int)pr.top + 120;
    if (y + 468 > work.bottom) y = (int)work.bottom - 468;
    if (y < work.top) y = (int)work.top;
    SetWindowPos(g_hPalette, HWND_TOPMOST, x, y, 360, 468, SWP_SHOWWINDOW);
    InvalidateRect(g_hPalette, nullptr, TRUE);
    Log("palette window shown left of panel x=%d y=%d target=%d color=#%02X%02X%02X",
        x, y, g_palTarget, GetRValue(PaletteTargetColor()),
        GetGValue(PaletteTargetColor()), GetBValue(PaletteTargetColor()));
}



// ---------- language switch (v1.5) ----------
static void ApplyLanguage(int lang, bool save) {
    g_lang = lang ? 1 : 0;
    if (save) {
        std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
        WritePrivateProfileStringW(L"ui", L"lang",
                                   g_lang ? L"en" : L"ru", ini.c_str());
    }
    Log("ui language -> %s", g_lang ? "en" : "ru");
    RelabelRegistered();
    for (auto& si : g_sections)
        if (si.arrow) SetWindowTextW(si.arrow,
            si.expanded ? L"\u25be" : L"\u25b8");
    // Dynamic labels: re-render through existing refresh paths.
    RefreshModeButtons();
    UpdateLimitLabels();
    UpdateEppLabel();
    UpdateFanLabels();
    RefreshFpsSection();
    RefreshDisplaySection();
    GpSyncUi();
    RemapSyncLabels();
    LegionSyncLabels();
    MacroSyncUi();
    RefreshSystemSection();
    RefreshProfilesSection();
    RefreshAutoProfileUi();
    RefreshSessionsUi();
    OvRefreshUi();
    TilesRefresh(); // v2.4.8
    AppearanceSyncLabels();
    SelfCheckRefreshUi(); // v2.7.2 dynamic summary
    WhatsNewRefreshLanguage(); // v2.9.0 changelog follows panel language
    RefreshStats();
    if (g_hHint) SetWindowTextW(g_hHint, g_navConnectedFwd()
        ? T(L"Стик — навигация · A — выбрать · B — назад · LB/RB — разделы")
        : T(L"Ctrl+Alt+C — показать/скрыть · Esc — скрыть · Ctrl+Alt+Q — выход"));
    for (int i = 0; i < 2; i++)
        if (g_hLangBtn[i]) InvalidateRect(g_hLangBtn[i], nullptr, TRUE);
    SetStatus(g_lang ? L"Language: English" : L"Язык: Русский");
    if (g_hwnd) RedrawWindow(g_hwnd, nullptr, nullptr,
                             RDW_INVALIDATE | RDW_ALLCHILDREN);
}

static void BuildLayout(HWND hwnd, int W, int H) {
    const int M = 16;                 // margin
    const int CW = W - 2 * M;         // content width
    // Fixed header: title, mode, live stats.
    int y = 12;
    MkStatic(hwnd, L"LunaControl v2.11.0", M, y, 280, 30, g_fontTitle);
    // v2.7.4 self-check error signal in the header, hidden
    // while everything needed works.
    g_hSelfWarn = MkStatic(hwnd, L"", M + 228, y + 4, CW - 228 - 48,
                           24, g_fontBold, SS_RIGHT);
    UnregisterLabel(g_hSelfWarn); // dynamic text, own refresh
    ShowWindow(g_hSelfWarn, SW_HIDE);
    MkButton(hwnd, L"✕", IDC_CLOSE, W - M - 40, y, 40, 36);
    y += 38;
    // Plain header lines (style 1, as before). Created always;
    // ApplyAppearanceLayout shows cards XOR these lines.
    g_hModeLabel = MkStatic(hwnd, L"Режим: --", M, y, CW, 24, g_fontBold);
    g_hStats1 = MkStatic(hwnd, L"CPU --    GPU --    VR --", M, y + 28, CW, 24, g_font);
    g_hStats2 = MkStatic(hwnd, L"Кулер --    Батарея --", M, y + 54, CW, 24, g_font);
    UnregisterLabel(g_hModeLabel); // dynamic text, own refresh
    UnregisterLabel(g_hStats1);
    UnregisterLabel(g_hStats2);
    // Test header cards (style 0, default): two rows of three
    // owner-drawn plates in tile style. Row 1 temperatures,
    // row 2 mode / fan / battery (battery widest, its value
    // carries percent + state + time). No tab stop: header
    // info is read-only, stick focus stays on real controls.
    {
        const wchar_t* init[6] = {L"CPU/GPU\n--", L"PWR\n--",
            L"VR\n--", L"Режим\n--", L"Кулер\n--", L"Батарея\n--"};
        int tw = (CW - 2 * 8) / 3;
        for (int i = 0; i < 3; i++)
            g_hHeaderCard[i] = MkStatic(hwnd, init[i],
                M + i * (tw + 8), y, tw, 54, g_font, SS_OWNERDRAW);
        int mw = (CW - 2 * 8) * 28 / 100;
        int fw = (CW - 2 * 8) * 32 / 100;
        int bw2 = CW - 2 * 8 - mw - fw;
        g_hHeaderCard[3] = MkStatic(hwnd, init[3], M, y + 62,
                                    mw, 54, g_font, SS_OWNERDRAW);
        g_hHeaderCard[4] = MkStatic(hwnd, init[4], M + mw + 8,
                                    y + 62, fw, 54, g_font,
                                    SS_OWNERDRAW);
        g_hHeaderCard[5] = MkStatic(hwnd, init[5],
            M + mw + fw + 16, y + 62, bw2, 54, g_font,
            SS_OWNERDRAW);
        for (int i = 0; i < 6; i++)
            UnregisterLabel(g_hHeaderCard[i]); // dynamic values
    }
    // Cards: 50 + 54 + 8 + 54 + 8 = 174. Plain: 138 as before.
    g_viewTop = g_headerStyle == 0 ? 174 : 138;
    const int bottomH = 108; // v2.2.6 hint + 3-line status           // hint + status, fixed
    g_viewH = H - g_viewTop - bottomH;
    if (g_viewH < 100) g_viewH = 100;

    // Viewport: exactly the middle region between header and footer.
    // WS_CLIPCHILDREN + its own bounds clip the canvas, so scrolled
    // content can never paint over the fixed header/footer.
    g_hContent = CreateWindowExW(0, L"LunaControlContent", nullptr,
                                 WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
                                 0, g_viewTop, W, g_viewH, hwnd, nullptr,
                                 GetModuleHandleW(nullptr), nullptr);
    g_hCanvas = CreateWindowExW(0, L"LunaControlContent", nullptr,
                                WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
                                0, 0, W, 10, g_hContent, nullptr,
                                GetModuleHandleW(nullptr), nullptr);
    HWND c = g_hCanvas;
    // No system touch gestures (pan/flick/press-and-hold): WM_POINTER
    // drag scrolling handles touch directly without gesture delay.
    {
        GESTURECONFIG gc{0, 0, GC_ALLGESTURES};
        SetGestureConfig(g_hContent, 0, 1, &gc, sizeof(gc));
        SetGestureConfig(g_hCanvas, 0, 1, &gc, sizeof(gc));
    }
    y = 2;
    g_sepBaseY.clear();
    // v1.6: separator line above a section header.
    auto Sep = [&]() { g_sepBaseY.push_back(y + 2); y += 12; };
    (void)Sep;
    g_sections.clear();
    // v1.8: collapsible section header row: title + arrow right.
    auto Section = [&](const wchar_t* title) {
        int idx = (int)g_sections.size();
        SectionInfo si;
        si.expanded = idx < SECTION_COUNT && g_sectionExpandedInit[idx];
        if (idx > 0) { g_sepBaseY.push_back(y + 2); y += 12; }
        si.blockTop = idx > 0 ? y - 12 : y;
        si.headerTop = y;
        si.header = MkStatic(c, title, M, y, CW - 52, 28,
                             g_fontSection, SS_NOTIFY);
        SetWindowLongPtrW(si.header, GWLP_ID, IDC_SECTION_HDR0 + idx);
        si.arrow = MkButton(c, si.expanded ? L"\u25be" : L"\u25b8",
                            IDC_SECTION0 + idx, M + CW - 44, y - 2, 44, 36);
        si.headerBottom = y + 34;
        g_sections.push_back(si);
        y += 36;
    };

    Section(L"Плитки"); // v2.4.8: frequent functions, 3 per row
    {
        int tw = (CW - 2 * 8) / 3;
        for (int i = 0; i < TILE_MAX; i++) {
            int col = i % 3, row = i / 3;
            g_hTile[i] = MkButton(c, L"TDP", IDC_TILE0 + i,
                                  M + col * (tw + 8), y + row * 80,
                                  tw, 72);
            UnregisterLabel(g_hTile[i]); // dynamic name+state text
        }
        y += 4 * 80; // base reserves max rows; layout delta shrinks
        g_tilesAddRowTop = y;
        int bw = (CW - 8) / 2;
        g_hTileAdd = MkButton(c, L"+ Добавить", IDC_TILE_ADD,
                              M, y, bw, 44);
        g_hTileEdit = MkButton(c, L"Изменить", IDC_TILE_EDIT,
                               M + bw + 8, y, bw, 44);
        UnregisterLabel(g_hTileEdit); // text toggles Edit/Done
        y += 52;
        g_hTilePrev = MkButton(c, L"◀", IDC_TILE_PREV, M, y, 52, 40);
        g_hTileEditLabel = MkStatic(c, L"Плитки", M + 60, y + 6,
                                    CW - 60 - 60 - 104, 28, g_fontBold);
        UnregisterLabel(g_hTileEditLabel);
        g_hTileNext = MkButton(c, L"▶", IDC_TILE_NEXT,
                               M + CW - 52 - 96, y, 52, 40);
        g_hTileRemove = MkButton(c, L"Убрать", IDC_TILE_REMOVE,
                                 M + CW - 88, y, 88, 40);
        y += 48;
    }
    Section(L"Режимы (TDP)"); // v1.9: mode buttons + limits merged
    {
        const wchar_t* names[4] = {L"Quiet", L"Balanced", L"Performance", L"Custom"};
        const int ids[4] = {IDC_MODE_QUIET, IDC_MODE_BALANCED, IDC_MODE_PERF, IDC_MODE_CUSTOM};
        int bw = (CW - 3 * 8) / 4;
        for (int i = 0; i < 4; i++)
            g_hModeBtn[i] = MkButton(c, names[i], ids[i], M + i * (bw + 8), y, bw, 42);
    }
    y += 54;
    MkStatic(c, L"Лимиты режима (Вт)", M, y, CW, 24, g_fontBold); y += 28;
    struct Row { const wchar_t* name; int id; int lo, hi, val; HWND* slider; HWND* valLabel; };
    Row rows[3] = {
        {L"SPL",  IDC_SPL,  5, 30, 20, &g_hSpl,  &g_hSplVal},
        {L"SPPT", IDC_SPPT, 5, 35, 23, &g_hSppt, &g_hSpptVal},
        {L"FPPT", IDC_FPPT, 5, 41, 27, &g_hFppt, &g_hFpptVal},
    };
    for (auto& r : rows) {
        MkStatic(c, r.name, M, y + 6, 52, 24, g_font);
        *r.slider = MkSlider(c, r.id, M + 56, y, CW - 56 - 64, r.lo, r.hi, r.val);
        *r.valLabel = MkStatic(c, L"--", M + CW - 60, y + 6, 60, 24, g_font);
        y += 42;
    }
    MkButton(c, L"Применить лимиты", IDC_APPLY_LIMITS, M, y, CW, 44);
    y += 58;

    Section(L"Приоритет CPU/GPU (EPP)");
    MkStatic(c, L"0 = CPU", M, y + 6, 56, 24, g_font);
    g_hEpp = MkSlider(c, IDC_EPP, M + 60, y, CW - 60 - 64 - 70, 0, 100, 70);
    MkStatic(c, L"100 = GPU", M + CW - 130, y + 6, 70, 24, g_font);
    g_hEppVal = MkStatic(c, L"--", M + CW - 56, y + 6, 56, 24, g_fontBold);
    y += 42;
    MkButton(c, L"Применить EPP", IDC_APPLY_EPP, M, y, CW, 44);
    y += 58;
    MkStatic(c, L"Потоки CPU (парковка ядер)", M, y, CW, 24, g_fontBold); y += 28;
    {
        int logical = LogicalProcessors();
        MkStatic(c, L"2", M, y + 6, 24, 24, g_font);
        g_hThreads = MkSlider(c, IDC_CPU_THREADS, M + 28, y, CW - 28 - 110, 2, logical, logical);
        g_hThreadsVal = MkStatic(c, L"--", M + CW - 106, y + 6, 106, 24, g_fontBold);
        y += 42;
    }
    MkStatic(c, L"Меньше потоков — тише и холоднее, максимум справа = без лимита. Действует сразу, обратимо кнопкой «Без лимита».", M, y, CW, 66, g_font); y += 70;
    {
        int bw = (CW - 8) / 2;
        MkButton(c, L"Применить потоки", IDC_APPLY_THREADS, M, y, bw, 44);
        MkButton(c, L"Без лимита", IDC_THREADS_RESET, M + bw + 8, y, bw, 44);
        y += 58;
    }

    Section(L"Лимит FPS (RTSS)");
    g_hFpsInfo = MkStatic(c, L"Текущий лимит: --", M, y, CW, 22, g_font); y += 26;
    {
        const wchar_t* names[8] = {L"Выкл", L"30", L"40", L"50",
                                   L"60", L"90", L"120", L"144"};
        int bw = (CW - 3 * 6) / 4;
        for (int i = 0; i < 8; i++)
            g_hFpsBtn[i] = MkButton(c, names[i], IDC_FPS0 + i,
                                    M + (i % 4) * (bw + 6),
                                    y + (i / 4) * 46, bw, 40);
        y += 92;
    }
    MkStatic(c, L"RTSS нужен только для гладкого произвольного лимита FPS: датчики и кадры свои, а в игре обычно есть свой лимит",
             M, y, CW, 66, g_font); y += 70; // v2.5.7 recommendation, not a requirement
    g_hRtssInfo = MkStatic(c, L"RTSS: --", M, y, CW, 24, g_font);
    UnregisterLabel(g_hRtssInfo); // dynamic: RefreshRtssSection owns it
    y += 28;
    g_hRtssBtn = MkButton(c, L"Установить RTSS", IDC_RTSS_INSTALL,
                          M, y, CW, 42);
    UnregisterLabel(g_hRtssBtn); // dynamic text: RefreshRtssSection owns it
    y += 56;

    Section(L"Кулер — кривая (%)");
    MkStatic(c, L"Кривая пишется упакованной таблицей прошивки (Method 6)", M, y, CW, 22, g_font); y += 26;
    for (int i = 0; i < 10; i++) {
        wchar_t tb[16]; swprintf(tb, 16, L"%d°C", (i + 1) * 10);
        g_hFanTemp[i] = MkStatic(c, tb, M, y + 4, 52, 24, g_font);
        g_hFanSlider[i] = MkSlider(c, IDC_FAN_SLIDER0 + i, M + 56, y,
                                   CW - 56 - 64, 0, 100, g_fanInitial[i], 30);
        g_hFanVal[i] = MkStatic(c, L"--", M + CW - 60, y + 4, 60, 24, g_font);
        y += 34;
    }
    y += 4;
    MkButton(c, L"Применить кривую", IDC_FAN_APPLY, M, y, CW, 44);
    y += 52;
    {
        int bw = (CW - 3 * 8) / 4; // v2.2.4: four presets in one row
        MkButton(c, L"Тихий", IDC_FAN_QUIET, M, y, bw, 42);
        MkButton(c, L"Игровой", IDC_FAN_GAMING, M + bw + 8, y, bw, 42);
        MkButton(c, L"Заводская", IDC_FAN_FACTORY, M + 2 * (bw + 8), y, bw, 42);
        MkButton(c, L"Макс", IDC_FAN_MAX, M + 3 * (bw + 8), y, bw, 42);
    }
    y += 50;
    MkButton(c, L"Сброс к исходной", IDC_FAN_RESET, M, y, CW, 42);
    y += 50;
    g_hFanCooling = MkCheck(c, L"Полная скорость кулера", IDC_FAN_COOLING, M, y, CW);
    y += 48;

    Section(L"Экран и звук");
    {
        int bw = (CW - 8) / 2;
        const wchar_t* resNames[4] = {L"1280×800", L"1600×1000", L"1920×1200", L"2560×1600"};
        for (int i = 0; i < 4; i++) {
            g_hResBtn[i] = MkButton(c, resNames[i], IDC_RES0 + i,
                                    M + (i % 2) * (bw + 8), y + (i / 2) * 50, bw, 42);
        }
        y += 100;
        g_hHzBtn[0] = MkButton(c, L"60 Гц", IDC_HZ60, M, y, bw, 42);
        g_hHzBtn[1] = MkButton(c, L"144 Гц", IDC_HZ144, M + bw + 8, y, bw, 42);
        y += 50;
    }
    MkStatic(c, L"Яркость", M, y + 6, 76, 24, g_font);
    g_hBright = MkSlider(c, IDC_BRIGHT, M + 80, y, CW - 80 - 56, 0, 100, 56);
    g_hBrightVal = MkStatic(c, L"--", M + CW - 52, y + 6, 52, 24, g_font);
    y += 42;
    MkStatic(c, L"Громкость", M, y + 6, 76, 24, g_font);
    g_hVol = MkSlider(c, IDC_VOL, M + 80, y, CW - 80 - 56, 0, 100, 50);
    g_hVolVal = MkStatic(c, L"--", M + CW - 52, y + 6, 52, 24, g_font);
    y += 42;
    g_hMute = MkCheck(c, L"Без звука (Mute)", IDC_MUTE, M, y, CW); y += 40;
    // v1.8.5: mic mute moved here from System (user request).
    g_hSysMic = MkCheck(c, L"Микрофон выключен (Mute)", IDC_SYS_MIC, M, y, CW); y += 40;
    // v2.0.1: warm evening filter (gamma ramp, reversible).
    g_hWarmEnable = MkCheck(c, L"Тёплый фильтр", IDC_WARM_ENABLE, M, y, CW);
    y += 40;
    MkStatic(c, L"Тепло", M, y + 6, 76, 24, g_font);
    g_hWarmSlider = MkSlider(c, IDC_WARM_SLIDER, M + 80, y, CW - 80 - 56,
                             0, 100, 50);
    g_hWarmVal = MkStatic(c, L"50%", M + CW - 52, y + 6, 52, 24, g_font);
    y += 42;
    MkStatic(c, L"Гамма-фильтр для вечера: обратим, скриншоты не затрагивает. 0% — обычный цвет",
             M, y, CW, 40, g_font);
    y += 44;
    // v2.9.0: RSR/RIS driver features (ADLX). State comes from
    // the driver on panel open; ranges from the driver too.
    g_hRsrEnable = MkCheck(c, L"RSR (Radeon Super Resolution)", IDC_RSR_ENABLE, M, y, CW);
    y += 40;
    MkStatic(c, L"Резкость RSR", M, y + 6, 110, 24, g_font);
    g_hRsrSharp = MkSlider(c, IDC_RSR_SHARP, M + 114, y, CW - 114 - 52, 0, 100, 0);
    g_hRsrVal = MkStatic(c, L"--", M + CW - 48, y + 6, 48, 24, g_font);
    UnregisterLabel(g_hRsrVal);
    y += 42;
    // Test 2027-01-01: multi-line RSR hint (GPU Scaling,
    // global vs per-game profile, borderless vs exclusive).
    g_hRsrHint = MkStatic(c, L"", M, y, CW, 110, g_font);
    UnregisterLabel(g_hRsrHint); // dynamic: GfxSyncUi owns it
    y += 114;
    g_hRisEnable = MkCheck(c, L"RIS (Radeon Image Sharpening)", IDC_RIS_ENABLE, M, y, CW);
    y += 40;
    MkStatic(c, L"Резкость RIS", M, y + 6, 110, 24, g_font);
    g_hRisSharp = MkSlider(c, IDC_RIS_SHARP, M + 114, y, CW - 114 - 52, 0, 100, 0);
    g_hRisVal = MkStatic(c, L"--", M + CW - 48, y + 6, 48, 24, g_font);
    UnregisterLabel(g_hRisVal);
    y += 42;
    g_hRisHint = MkStatic(c, L"", M, y, CW, 24, g_font);
    UnregisterLabel(g_hRisHint); // dynamic: GfxSyncUi owns it
    y += 28;
    y += 8; // v1.9: Wi-Fi/Bluetooth moved to Advanced
    Section(L"Оверлей");
    // v2.9.0: no enable checkbox; Сверху/Слева/Выключен below is
    // the single overlay control (kraskpk feedback).
    g_hOvAlerts = MkCheck(c, L"Подсветка предупреждений (жёлтый/красный)",
                          IDC_OV_ALERTS, M, y, CW);
    y += 40;
    g_hOvBatTime = MkCheck(c, L"Время батареи в оверлее (BAT 72% ~2:15)",
                           IDC_OV_BATTIME, M, y, CW);
    y += 40;
    MkStatic(c, L"Источник кадров", M, y, CW, 24, g_font); y += 26;
    {
        const wchar_t* names[3] = {L"Свой", L"RTSS", L"Авто"};
        int bw = (CW - 2 * 8) / 3;
        for (int i = 0; i < 3; i++)
            g_hOvFsrc[i] = MkButton(c, names[i], IDC_OV_FSRC0 + i,
                                    M + i * (bw + 8), y, bw, 42);
        y += 50;
    }
    MkStatic(c, L"Стиль", M, y, CW, 24, g_font); y += 26;
    {
        const wchar_t* names[2] = {L"Классический", L"Steam Deck"};
        int bw = (CW - 8) / 2;
        for (int i = 0; i < 2; i++)
            g_hOvStyle[i] = MkButton(c, names[i], IDC_OV_STYLE0 + i,
                                     M + i * (bw + 8), y, bw, 42);
        y += 50;
    }
    g_hOvInfo = MkStatic(c, L"Встроенный оверлей: --", M, y, CW, 40, g_font);
    y += 44;
    {
        const wchar_t* names[3] = {L"Сверху", L"Слева", L"Выключен"};
        int bw = (CW - 2 * 8) / 3;
        for (int i = 0; i < 3; i++)
            g_hOvLayout[i] = MkButton(c, names[i], IDC_OV_LAYOUT0 + i,
                                      M + i * (bw + 8), y, bw, 42);
        y += 50;
    }
    MkStatic(c, L"Шрифт", M, y + 6, 56, 24, g_font);
    g_hOvFont = MkSlider(c, IDC_OV_FONT, M + 60, y, CW - 60 - 52,
                         10, 24, 14);
    g_hOvFontVal = MkStatic(c, L"14", M + CW - 48, y + 6, 48, 24,
                            g_fontBold);
    y += 42;
    // v2.9.0: plate + outline for the classic style (the Steam
    // Deck bar has its own dark background). Both independent:
    // either, both or neither.
    g_hOvBg = MkCheck(c, L"Подложка оверлея (классический стиль)",
                      IDC_OV_BG, M, y, CW);
    y += 40;
    MkStatic(c, L"Прозрачность фона", M, y + 6, 110, 24, g_font);
    g_hOvBgTransp = MkSlider(c, IDC_OV_BG_TRANSP, M + 114, y,
                              CW - 114 - 52, 0, 90, 35);
    g_hOvBgVal = MkStatic(c, L"35%", M + CW - 48, y + 6, 48, 24,
                          g_fontBold);
    UnregisterLabel(g_hOvBgVal); // dynamic value, OvRefreshUi owns it
    y += 42;
    g_hOvOutline = MkCheck(c, L"Обводка текста (классический стиль)",
                           IDC_OV_OUTLINE, M, y, CW);
    y += 40;
    MkStatic(c, L"Палитра", M, y, CW, 24, g_font); y += 26;
    {
        const wchar_t* names[5] = {L"Классика", L"Неон", L"Пастель",
                                   L"Монохром", L"Тёплая"};
        int bw = (CW - 4 * 6) / 5;
        for (int i = 0; i < 5; i++)
            g_hOvPalette[i] = MkButton(c, names[i],
                                       IDC_OV_PALETTE0 + i,
                                       M + i * (bw + 6), y, bw, 40);
        y += 48;
    }
    MkStatic(c, L"Пресеты", M, y, CW, 24, g_font); y += 26;
    {
        const wchar_t* names[4] = {L"Полный", L"Минимум",
                                   L"Температуры", L"Только FPS"};
        int bw = (CW - 8) / 2;
        for (int i = 0; i < 4; i++)
            MkButton(c, names[i], IDC_OV_PRESET0 + i,
                     M + (i % 2) * (bw + 8), y + (i / 2) * 50, bw, 42);
        y += 100;
    }
    MkStatic(c, L"Параметры", M, y, CW, 24, g_font); y += 26;
    {
        int bw = CW / 3;
        for (int i = 0; i < OVB_COUNT; i++)
            g_hOvBlock[i] = MkCheck(c, OV_BLOCK_LABELS[i],
                                    IDC_OV_BLOCK0 + i,
                                    M + (i % 3) * bw, y + (i / 3) * 38, bw);
        y += 5 * 38;
    }
    y += 8;

    Section(L"Геймпад");
    g_hGpInfo = MkStatic(c, L"Контроллеры: --", M, y, CW, 44, g_font); y += 44;
    MkStatic(c, L"Вибрация", M, y + 6, 76, 24, g_font);
    {
        const wchar_t* names[4] = {L"Выкл", L"Слабая", L"Средняя", L"Сильная"};
        int bw = (CW - 80 - 3 * 6) / 4;
        for (int i = 0; i < 4; i++)
            g_hGpVib[i] = MkButton(c, names[i], IDC_GP_VIB0 + i,
                                   M + 80 + i * (bw + 6), y, bw, 40);
    }
    y += 48;
    g_hGpLight = MkCheck(c, L"Подсветка стиков", IDC_GP_LIGHT, M, y, CW); y += 40;
    MkStatic(c, L"Яркость подсветки", M, y + 6, 130, 24, g_font);
    g_hGpBright = MkSlider(c, IDC_GP_BRIGHT, M + 134, y, CW - 134 - 52, 0, 100, 100);
    g_hGpBrightVal = MkStatic(c, L"--", M + CW - 48, y + 6, 48, 24, g_font);
    y += 42;
    {
        const wchar_t* names[6] = {L"Красный", L"Зелёный", L"Синий",
                                   L"Фиолет.", L"Оранж.", L"Белый"};
        int bw = (CW - 2 * 6) / 3;
        for (int i = 0; i < 6; i++)
            g_hGpColor[i] = MkButton(c, names[i], IDC_GP_COLOR0 + i,
                                     M + (i % 3) * (bw + 6), y + (i / 3) * 46, bw, 40);
        y += 92;
    }
    {
        const wchar_t* names[4] = {L"Статич.", L"Пульс", L"Динамика", L"Спираль"};
        int bw = (CW - 3 * 6) / 4;
        for (int i = 0; i < 4; i++)
            g_hGpLMode[i] = MkButton(c, names[i], IDC_GP_LMODE0 + i,
                                     M + i * (bw + 6), y, bw, 40);
    }
    y += 48;
    g_hGpTouch = MkCheck(c, L"Тачпад", IDC_GP_TOUCH, M, y, CW); y += 40;
    MkStatic(c, L"Вибрация тачпада", M, y + 6, 130, 24, g_font);
    {
        const wchar_t* names[4] = {L"Выкл", L"Слабая", L"Средняя", L"Сильная"};
        int bw = (CW - 134 - 3 * 6) / 4;
        for (int i = 0; i < 4; i++)
            g_hGpTpVib[i] = MkButton(c, names[i], IDC_GP_TPVIB0 + i,
                                     M + 134 + i * (bw + 6), y, bw, 40);
    }
    y += 48;
    MkStatic(c, L"Сон контроллеров", M, y, CW, 24, g_fontSection); y += 26;
    MkStatic(c, L"Через какое время бездействия контроллеры уходят в сон. «Никогда» — не уходить в сон. Текущее значение из контроллера не читается — подсвечено сохранённое в программе.",
             M, y, CW, 66, g_font); y += 66;
    {
        const wchar_t* names[6] = {L"5 мин", L"10 мин", L"15 мин",
                                   L"30 мин", L"60 мин", L"Никогда"};
        int bw = (CW - 2 * 6) / 3;
        for (int i = 0; i < 6; i++)
            g_hGpSleep[i] = MkButton(c, names[i], IDC_GP_SLEEP0 + i,
                                     M + (i % 3) * (bw + 6),
                                     y + (i / 3) * 46, bw, 40);
        y += 92;
    }
    MkStatic(c, L"Переназначение кнопок", M, y, CW, 24, g_fontSection); y += 26;
    MkStatic(c, L"Текущие назначения из контроллера не читаются — показаны сохранённые в программе. Стрелки применяют сразу.",
             M, y, CW, 66, g_font); y += 66;
    {
        const wchar_t* names[5] = {L"Y1", L"Y2", L"Y3", L"M2", L"M3"};
        for (int i = 0; i < 5; i++) {
            MkStatic(c, names[i], M, y + 8, 36, 24, g_fontBold);
            MkButton(c, L"◀", IDC_GP_REMAP_PREV0 + i, M + 40, y, 44, 40);
            g_hGpRemapVal[i] = MkStatic(c, L"По умолчанию", M + 92, y + 8,
                                        CW - 92 - 52, 24, g_font);
            MkButton(c, L"▶", IDC_GP_REMAP_NEXT0 + i, M + CW - 44, y, 44, 40);
            y += 46;
        }
    }
    MkButton(c, L"Сброс всех кнопок", IDC_GP_REMAP_RESET, M, y, CW, 40);
    y += 48;
    MkStatic(c, L"Кнопки Legion L / Legion R", M, y, CW, 24, g_fontSection); y += 26;
    MkStatic(c, L"Короткое нажатие — при отпускании, удержание 0,6 с — длинное действие. Работают без Legion Space, пока запущена LunaControl.",
             M, y, CW, 66, g_font); y += 66;
    {
        const wchar_t* names[2] = {L"Legion L", L"Legion R"};
        for (int i = 0; i < 2; i++) {
            MkStatic(c, names[i], M, y + 8, 76, 24, g_fontBold);
            MkButton(c, L"◀", IDC_LEGION_PREV0 + i, M + 80, y, 44, 40);
            g_hLegionVal[i] = MkStatic(c, L"Ничего", M + 132, y + 8,
                                       CW - 132 - 52, 24, g_font);
            MkButton(c, L"▶", IDC_LEGION_NEXT0 + i, M + CW - 44, y, 44, 40);
            y += 46;
        }
        // v1.9.1: long-press rows, same action list
        const wchar_t* longNames[2] = {L"Legion L (длинное)",
                                       L"Legion R (длинное)"};
        for (int i = 0; i < 2; i++) {
            MkStatic(c, longNames[i], M, y + 8, 162, 24, g_fontBold); // v2.8.0: Legion R (long) fully visible
            MkButton(c, L"◀", IDC_LEGION_LONG_PREV0 + i, M + 166, y, 44, 40);
            g_hLegionLongVal[i] = MkStatic(c, L"Ничего", M + 218, y + 8,
                                           CW - 218 - 52, 24, g_font);
            MkButton(c, L"▶", IDC_LEGION_LONG_NEXT0 + i, M + CW - 44, y, 44, 40);
            y += 46;
        }
    }
    y += 2;

    MkStatic(c, L"Макросы", M, y, CW, 24, g_fontSection); y += 26;
    MkStatic(c, L"Назначь макрос кнопкам Y1/Y2/Y3/M2/M3 стрелками выше или кнопкам Legion L/R",
             M, y, CW, 44, g_font); y += 44;
    MkStatic(c, L"Макросы на Y1/Y2/Y3/M2/M3 срабатывают напрямую по кнопкам, пока запущена LunaControl",
             M, y, CW, 44, g_font); y += 44;
    MkButton(c, L"◀", IDC_MACRO_PREV, M, y, 44, 40);
    g_hMacroName = MkStatic(c, L"Макрос 1", M + 52, y + 8, 120, 24, g_fontBold);
    UnregisterLabel(g_hMacroName); // dynamic text, MacroSyncUi owns it
    MkButton(c, L"▶", IDC_MACRO_NEXT, M + 176, y, 44, 40);
    {
        int bw = (CW - 228 - 2 * 6) / 3;
        g_hMacroRecord = MkButton(c, L"Записать", IDC_MACRO_RECORD,
                                  M + 228, y, bw, 40);
        UnregisterLabel(g_hMacroRecord); // text flips Record/Stop, MacroSyncUi owns it
        MkButton(c, L"Очистить", IDC_MACRO_CLEAR, M + 228 + bw + 6, y, bw, 40);
        MkButton(c, L"Тест", IDC_MACRO_TEST, M + 228 + 2 * (bw + 6), y, bw, 40);
    }
    y += 46;
    g_hMacroSteps = MkStatic(c, L"пустой", M, y, CW, 66, g_font);
    UnregisterLabel(g_hMacroSteps); // dynamic steps text, MacroSyncUi owns it
    y += 70;
    // Macro mode for the selected slot: normal / repeat
    // while held / hold key (push-to-talk). All three stay
    // available, the user chooses.
    MkStatic(c, L"Режим макроса", M, y + 6, 130, 24, g_font);
    {
        const wchar_t* names[3] = {L"Обычный", L"Повтор",
                                   L"Удержание клавиши"};
        int bw = (CW - 134 - 2 * 6) / 3;
        for (int i = 0; i < 3; i++)
            g_hMacroMode[i] = MkButton(c, names[i],
                IDC_MACRO_MODE0 + i, M + 134 + i * (bw + 6), y, bw, 40);
    }
    y += 48;
    MkStatic(c, L"Интервал повтора", M, y + 6, 150, 24, g_font);
    g_hMacroRepeatMs = MkSlider(c, IDC_MACRO_REPEAT_MS, M + 154, y,
                                CW - 154 - 64, 50, 1000, 200);
    SendMessageW(g_hMacroRepeatMs, TBM_SETLINESIZE, 0, 50);
    SendMessageW(g_hMacroRepeatMs, TBM_SETPAGESIZE, 0, 50);
    g_hMacroRepeatVal = MkStatic(c, L"200 мс", M + CW - 60, y + 6,
                                 60, 24, g_font);
    UnregisterLabel(g_hMacroRepeatVal); // dynamic, MacroSyncUi owns it
    y += 42;
    {
        const wchar_t* names[5] = {L"Ctrl+C", L"Ctrl+V", L"Alt+Tab",
                                   L"Win+D", L"Win+Shift+S"};
        int bw = (CW - 4 * 6) / 5;
        for (int i = 0; i < 5; i++)
            MkButton(c, names[i], IDC_MACRO_PRESET0 + i,
                     M + i * (bw + 6), y, bw, 40);
        y += 48;
        // v2.3.1: window cycle presets (Alt+Tab bounces between
        // two windows; these walk the whole list)
        int bw2 = (CW - 6) / 2;
        MkButton(c, L"Следующее окно", IDC_MACRO_WIN_NEXT,
                 M, y, bw2, 40);
        MkButton(c, L"Предыдущее окно", IDC_MACRO_WIN_PREV,
                 M + bw2 + 6, y, bw2, 40);
        y += 48;
    }
    // v2.6.3 stick cursor: one stick drives the cursor,
    // paused while the panel is open; v2.6.4 LT/RT clicks.
    MkStatic(c, L"Стик-курсор", M, y, CW, 24, g_fontSection); y += 26;
    MkStatic(c, L"Один из стиков двигает курсор, LT и RT кликают левой и правой кнопкой мыши (назначение ниже). При открытой панели движение и клики приостановлены. В игре стик и триггеры продолжит видеть и игра, поэтому для игр удобна кнопка активации.",
             M, y, CW, 90, g_font); y += 90;
    g_hScEnable = MkCheck(c, L"Включить стик-курсор", IDC_SC_ENABLE, M, y, CW); y += 40;
    MkStatic(c, L"Чувствительность X", M, y + 6, 170, 24, g_font);
    g_hScSensX = MkSlider(c, IDC_SC_SENSX, M + 174, y, CW - 174 - 52, 0, 300, 70);
    g_hScSensXVal = MkStatic(c, L"--", M + CW - 48, y + 6, 48, 24, g_font);
    UnregisterLabel(g_hScSensXVal);
    y += 42;
    MkStatic(c, L"Чувствительность Y", M, y + 6, 170, 24, g_font);
    g_hScSensY = MkSlider(c, IDC_SC_SENSY, M + 174, y, CW - 174 - 52, 0, 300, 70);
    g_hScSensYVal = MkStatic(c, L"--", M + CW - 48, y + 6, 48, 24, g_font);
    UnregisterLabel(g_hScSensYVal);
    y += 42;
    MkStatic(c, L"Мёртвая зона стика", M, y + 6, 170, 24, g_font);
    g_hScDz = MkSlider(c, IDC_SC_DZ, M + 174, y, CW - 174 - 52, 0, 50, 12);
    g_hScDzVal = MkStatic(c, L"--", M + CW - 48, y + 6, 48, 24, g_font);
    UnregisterLabel(g_hScDzVal);
    y += 42;
    {
        struct ScRow { const wchar_t* label; int prev, next; HWND* val; };
        ScRow rows[3] = {
            {L"Стик", IDC_SC_STICK_PREV, IDC_SC_STICK_NEXT, &g_hScStickVal},
            {L"Кнопка активации", IDC_SC_ACT_PREV, IDC_SC_ACT_NEXT, &g_hScActVal},
            {L"Режим активации", IDC_SC_MODE_PREV, IDC_SC_MODE_NEXT, &g_hScModeVal},
        };
        for (auto& r : rows) {
            MkStatic(c, r.label, M, y + 8, 170, 24, g_font);
            MkButton(c, L"◀", r.prev, M + 174, y, 44, 40);
            *r.val = MkStatic(c, L"--", M + 226, y + 8, CW - 226 - 52, 24, g_font);
            UnregisterLabel(*r.val); // dynamic, StickCursorSyncUi owns it
            MkButton(c, L"▶", r.next, M + CW - 44, y, 44, 40);
            y += 46;
        }
    }
    MkStatic(c, L"Задержка активации", M, y + 6, 170, 24, g_font);
    g_hScActDelay = MkSlider(c, IDC_SC_ACTDELAY, M + 174, y, CW - 174 - 52, 0, 30, 3);
    g_hScActDelayVal = MkStatic(c, L"--", M + CW - 48, y + 6, 48, 24, g_font);
    UnregisterLabel(g_hScActDelayVal);
    y += 42;
    // v2.6.4 LT/RT clicks assignment + conflict warning.
    MkStatic(c, L"Клики LT/RT", M, y + 8, 170, 24, g_font);
    MkButton(c, L"◀", IDC_SC_CLICKS_PREV, M + 174, y, 44, 40);
    g_hScClicksVal = MkStatic(c, L"--", M + 226, y + 8, CW - 226 - 52, 24, g_font);
    UnregisterLabel(g_hScClicksVal); // dynamic, StickCursorSyncUi owns it
    MkButton(c, L"▶", IDC_SC_CLICKS_NEXT, M + CW - 44, y, 44, 40);
    y += 46;
    g_hScClicksWarn = MkStatic(c, L"", M, y, CW, 44, g_font);
    UnregisterLabel(g_hScClicksWarn); // dynamic warning, SyncUi owns it
    y += 48;
    MkStatic(c, L"Мёртвая зона лев. стика", M, y + 6, 170, 24, g_font);
    g_hGpDzL = MkSlider(c, IDC_GP_DZL, M + 174, y, CW - 174 - 52, 0, 50, 4);
    g_hGpDzLVal = MkStatic(c, L"--", M + CW - 48, y + 6, 48, 24, g_font);
    y += 42;
    MkStatic(c, L"Мёртвая зона прав. стика", M, y + 6, 170, 24, g_font);
    g_hGpDzR = MkSlider(c, IDC_GP_DZR, M + 174, y, CW - 174 - 52, 0, 50, 4);
    g_hGpDzRVal = MkStatic(c, L"--", M + CW - 48, y + 6, 48, 24, g_font);
    y += 48;
    // v1.9.8 calibration subsection (guided, one at a time).
    MkStatic(c, L"Калибровка", M, y, CW, 24, g_fontSection); y += 26;
    g_hCalInfo = MkStatic(c, L"Выбери, что калибровать. Одна калибровка за раз, контроллеры должны быть подключены. В конце мотор может дважды дёрнуться.",
                          M, y, CW, 66, g_font);
    UnregisterLabel(g_hCalInfo); // dynamic text, CalSyncUi owns it
    y += 70;
    {
        const wchar_t* names[4] = {L"Стик L", L"Стик R",
                                   L"Триггер L", L"Триггер R"};
        int bw = (CW - 8) / 2;
        for (int i = 0; i < 4; i++) {
            g_hCalBtn[i] = MkButton(c, names[i], IDC_GP_CAL0 + i,
                                    M + (i % 2) * (bw + 8),
                                    y + (i / 2) * 50, bw, 42);
            UnregisterLabel(g_hCalBtn[i]); // flips to Stop/Done, CalSyncUi owns it
        }
        y += 100;
    }
    g_hCalCancel = MkButton(c, L"Отмена калибровки",
                            IDC_GP_CAL_CANCEL, M, y, CW, 40);
    y += 56;
    CalSyncUi();
    // v2.0.0 gamepad test (roadmap item 6): live readout,
    // updated from NavPoll while this section is expanded.
    MkStatic(c, L"Тест геймпада", M, y, CW, 24, g_fontSection); y += 26;
    MkStatic(c, L"Нажимай кнопки и двигай стики — состояние обновляется вживую. B — скрыть панель",
             M, y, CW, 44, g_font); y += 46;
    g_hGpTestInfo = MkStatic(c, L"Геймпад не подключён (XInput)",
                             M, y, CW, 176, g_font);
    UnregisterLabel(g_hGpTestInfo); // dynamic text, GpTestRender owns it
    y += 182;

    Section(L"Быстрые действия"); // v1.9: was System; battery/charge -> Advanced
    {
        // v2.8.0 point 6: next/previous window removed from
        // quick actions; window cycling (Перекл. окон) stays.
        // The actions themselves remain in macros/remap.
        const wchar_t* names[11] = {
            L"Проводник", L"Диспетчер задач", L"Клавиатура",
            L"Свернуть окно", L"Закрыть окно", L"Завершить задачу",
            L"Скриншот", L"Ножницы", L"Esc", L"Гибернация",
            L"Перекл. окон"
        };
        const int act[11] = {0, 1, 2, 3, 4, 5, 6, 10, 8, 9, 7};
        int bw = (CW - 8) / 2;
        for (int i = 0; i < 11; i++)
            MkButton(c, names[i], IDC_SYS0 + act[i],
                     M + (i % 2) * (bw + 8), y + (i / 2) * 50, bw, 42);
        y += 306;
    }
    Section(L"Профили");
    MkStatic(c, L"Слот хранит режим, лимиты, EPP, кривую, FPS, экран, звук и геймпад",
             M, y, CW, 44, g_font); y += 44;
    for (int i = 0; i < PROFILE_COUNT; i++) {
        wchar_t b[64];
        swprintf(b, 64, T(L"Профиль %d: пустой"), i + 1);
        g_hProfInfo[i] = MkStatic(c, b, M, y, CW, 24, g_font); y += 28;
        int bw = (CW - 16) / 3;
        MkButton(c, L"Применить", IDC_PROF_APPLY0 + i, M, y, bw, 42);
        MkButton(c, L"Сохранить", IDC_PROF_SAVE0 + i, M + bw + 8, y, bw, 42);
        MkButton(c, L"Удалить", IDC_PROF_DELETE0 + i, M + 2 * (bw + 8), y, bw, 42);
        y += 50;
    }
    g_profilesAfterTop = y; // v2.8.0: rows above, rest shifts
    {
        int bw = (CW - 8) / 2;
        g_hProfAdd = MkButton(c, L"+ Добавить профиль", IDC_PROF_ADD, M, y, bw, 42);
        g_hProfRemove = MkButton(c, L"Убрать профиль", IDC_PROF_REMOVE,
                                 M + bw + 8, y, bw, 42);
        y += 50;
    }
    // v1.9.4: shared slot selector (rename + auto-profile bind)
    MkButton(c, L"◀", IDC_AUTO_PREV, M, y, 44, 40);
    g_hAutoSelVal = MkStatic(c, L"Профиль 1", M + 52, y + 8, CW - 108, 24,
                             g_fontBold);
    UnregisterLabel(g_hAutoSelVal); // dynamic, RefreshAutoProfileUi owns it
    MkButton(c, L"▶", IDC_AUTO_NEXT, M + CW - 44, y, 44, 40);
    y += 46;
    g_hProfNameEdit = CreateWindowExW(
        WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_TABSTOP |
            ES_AUTOHSCROLL,
        M, y, CW - 150, 42, c, (HMENU)(INT_PTR)IDC_PROF_NAME_EDIT,
        GetModuleHandleW(nullptr), nullptr);
    SendMessageW(g_hProfNameEdit, WM_SETFONT, (WPARAM)g_font, TRUE);
    SendMessageW(g_hProfNameEdit, EM_LIMITTEXT, 24, 0);
    SendMessageW(g_hProfNameEdit, EM_SETCUEBANNER, TRUE,
                 (LPARAM)T(L"Имя профиля"));
    MkButton(c, L"Переименовать", IDC_PROF_RENAME,
             M + CW - 142, y, 142, 42);
    y += 48;
    MkStatic(c, L"Выбери профиль стрелками, введи имя и нажми «Переименовать». Пустое имя — сброс к «Профиль N»",
             M, y, CW, 44, g_font); y += 48;
    // v1.9.3: auto profile per game
    g_hAutoEnable = MkCheck(c, L"Автопрофиль по игре",
                            IDC_AUTO_ENABLE, M, y, CW); y += 40;
    MkButton(c, L"Привязать текущую игру", IDC_AUTO_BIND,
             M, y, CW - 168, 40);
    MkButton(c, L"Отвязать", IDC_AUTO_UNBIND, M + CW - 160, y, 160, 40);
    y += 46;
    g_hAutoList = MkStatic(c, L"Привязок нет", M, y, CW, 70, g_font);
    UnregisterLabel(g_hAutoList); // dynamic, RefreshAutoProfileUi owns it
    y += 74;
    MkStatic(c, L"Открой панель поверх игры и нажми «Привязать текущую игру». Профиль применится сам при запуске игры, а после выхода вернётся прежний",
             M, y, CW, 66, g_font); y += 70;
    MkButton(c, L"Вернуть как было (при запуске)", IDC_PROF_RESTORE, M, y, CW, 42);
    y += 50;
    MkButton(c, L"Резервная копия настроек", IDC_PROF_BACKUP, M, y, CW, 42);
    y += 56;

    Section(L"Сессии");
    g_hSessEnable = MkCheck(c, L"Записывать игровые сессии", IDC_SESS_ENABLE, M, y, CW); y += 40;
    MkStatic(c, L"Только игровые сессии. Данные хранятся локально в папке Sessions и никуда не отправляются.", M, y, CW, 44, g_font); y += 46;
    g_hSessStatus = MkStatic(c, L"", M, y, CW, 44, g_font);
    UnregisterLabel(g_hSessStatus); y += 46;
    // v2.4.4 manual lists: mark current program as game / exclude it.
    {
        int bw = (CW - 8) / 2;
        MkButton(c, L"Назначить текущую программу игрой", IDC_SESS_MARK, M, y, bw, 58);
        MkButton(c, L"Исключить текущую программу", IDC_SESS_EXCLUDE, M + bw + 8, y, bw, 58);
        y += 64;
        MkButton(c, L"◀", IDC_SESS_GAME_PREV, M, y, 44, 40);
        g_hSessGameVal = MkStatic(c, L"", M + 52, y + 8, CW - 52 - 44 - 104, 24, g_font);
        UnregisterLabel(g_hSessGameVal);
        MkButton(c, L"▶", IDC_SESS_GAME_NEXT, M + CW - 44 - 104, y, 44, 40);
        MkButton(c, L"Убрать", IDC_SESS_GAME_REMOVE, M + CW - 96, y, 96, 40);
        y += 46;
        MkButton(c, L"◀", IDC_SESS_EXCL_PREV, M, y, 44, 40);
        g_hSessExclVal = MkStatic(c, L"", M + 52, y + 8, CW - 52 - 44 - 104, 24, g_font);
        UnregisterLabel(g_hSessExclVal);
        MkButton(c, L"▶", IDC_SESS_EXCL_NEXT, M + CW - 44 - 104, y, 44, 40);
        MkButton(c, L"Убрать", IDC_SESS_EXCL_REMOVE, M + CW - 96, y, 96, 40);
        y += 52;
    }
    g_hSessList = MkStatic(c, L"", M, y, CW, 110, g_font);
    UnregisterLabel(g_hSessList); y += 114;
    g_hSessPrevBtn = MkButton(c, L"◀", IDC_SESS_PREV, M, y, 44, 40);
    g_hSessSelVal = MkStatic(c, L"", M + 52, y + 8, CW - 108, 24, g_fontBold);
    UnregisterLabel(g_hSessSelVal);
    g_hSessNextBtn = MkButton(c, L"▶", IDC_SESS_NEXT, M + CW - 44, y, 44, 40);
    y += 46;
    g_hSessSummaryTitle = MkStatic(c, L"Сводка сессии", M, y, CW, 24, g_fontBold); y += 26;
    g_hSessSummary = MkStatic(c, L"", M, y, CW, 220, g_font);
    UnregisterLabel(g_hSessSummary); y += 224;
    g_hSessRecTitle = MkStatic(c, L"Рекомендации по сессиям", M, y, CW, 24, g_fontBold); y += 26;
    g_hSessRec = MkStatic(c, L"", M, y, CW, 330, g_font);
    UnregisterLabel(g_hSessRec); y += 334;
    g_hSessFolderBtn = MkButton(c, L"Открыть папку сессий", IDC_SESS_FOLDER, M, y, CW, 42);
    y += 48;
    g_hSessDeleteBtn = MkButton(c, L"Удалить все сессии", IDC_SESS_DELETE, M, y, CW, 42);
    y += 56;
    RefreshSessionsUi();

    Section(L"Внешний вид");
    MkStatic(c, L"Ширина панели", M, y + 6, 130, 24, g_font);
    g_hAppWidth = MkSlider(c, IDC_APP_WIDTH, M + 134, y,
                           CW - 134 - 52, 360, 640, g_panelWidth);
    g_hAppWidthVal = MkStatic(c, L"--", M + CW - 48, y + 6, 48, 24,
                              g_fontBold);
    y += 42;
    // Test: panel transparency + start screen choice.
    MkStatic(c, L"Прозрачность панели", M, y + 6, 150, 24, g_font);
    g_hPanelTransp = MkSlider(c, IDC_PANEL_TRANSP, M + 154, y,
                              CW - 154 - 52, 0, 60, g_panelTransparency);
    g_hPanelTranspVal = MkStatic(c, L"0%", M + CW - 48, y + 6, 48, 24,
                                 g_fontBold);
    y += 42;
    MkStatic(c, L"Стартовый экран", M, y, CW, 24, g_font); y += 26;
    {
        int bw = (CW - 8) / 2;
        g_hStartScreenBtn[0] = MkButton(c, L"Плитки",
                                        IDC_START_SCREEN0, M, y, bw, 42);
        g_hStartScreenBtn[1] = MkButton(c, L"Разделы",
                                        IDC_START_SCREEN0 + 1,
                                        M + bw + 8, y, bw, 42);
        y += 54;
    }
    MkStatic(c, L"Шапка", M, y, CW, 24, g_font); y += 26;
    {
        int bw = (CW - 8) / 2;
        g_hHeaderStyleBtn[0] = MkButton(c, L"Плашки",
                                        IDC_HEADER_STYLE0, M, y, bw, 42);
        g_hHeaderStyleBtn[1] = MkButton(c, L"Обычная",
                                        IDC_HEADER_STYLE0 + 1,
                                        M + bw + 8, y, bw, 42);
        y += 54;
    }
    MkStatic(c, L"Тема", M, y, CW, 24, g_font); y += 26;
    // v2.8.0 point 8: full palette instead of 10 themes.
    MkButton(c, L"Палитра", IDC_PALETTE, M, y, CW, 44);
    y += 52;
    MkButton(c, L"Цвет по умолчанию", IDC_PALETTE_RESET, M, y, CW, 44);
    y += 56;
    MkStatic(c, L"Язык / Language", M, y, CW, 24, g_font); y += 26;
    {
        int bw = (CW - 8) / 2;
        g_hLangBtn[0] = MkButton(c, L"Русский", IDC_LANG_RU, M, y, bw, 42);
        g_hLangBtn[1] = MkButton(c, L"English", IDC_LANG_EN,
                                 M + bw + 8, y, bw, 42);
        y += 54;
    }

    Section(L"Расширенные");
    g_hSysBatt = MkStatic(c, L"Батарея: --", M, y, CW, 68, g_font); y += 68; // v1.9.5 two lines
    g_hChargeLimit = MkCheck(c, L"Ограничение заряда 80%",
                             IDC_CHARGE_LIMIT, M, y, CW); y += 44;
    g_hWifi = MkCheck(c, L"Wi-Fi", IDC_WIFI, M, y, CW); y += 40;
    g_hBt = MkCheck(c, L"Bluetooth", IDC_BT, M, y, CW); y += 40;
    g_hBoost = MkCheck(c, L"CPU Boost", IDC_BOOST, M, y, CW); y += 40;
    g_hAutostart = MkCheck(c, L"Автозапуск с Windows", IDC_AUTOSTART, M, y, CW); y += 44;
    g_hStartupVib = MkCheck(c, L"Вибрация при запуске панели", IDC_STARTUP_VIB, M, y, CW); y += 48;
    SendMessageW(g_hStartupVib, BM_SETCHECK, g_startupVibration ? BST_CHECKED : BST_UNCHECKED, 0);
    MkButton(c, L"Сохранить настройки", IDC_SAVE_SETTINGS, M, y, CW, 44);
    y += 52;
    MkStatic(c, L"Сохраняет все текущие настройки; при запуске программы они применятся сами",
             M, y, CW, 48, g_font); y += 52;
    MkButton(c, L"Настроить LunaControl автоматически", IDC_AUTOSETUP,
             M, y, CW, 44);
    y += 52;
    MkStatic(c, L"Приводит основные функции к значениям по умолчанию; Bluetooth и Wi-Fi не трогает",
             M, y, CW, 48, g_font); y += 52;
    {   // v2.1.0 export/import + update check
        int bw = (CW - 8) / 2;
        MkButton(c, L"Экспорт настроек", IDC_EXPORT_SETTINGS, M, y, bw, 44);
        MkButton(c, L"Импорт настроек", IDC_IMPORT_SETTINGS,
                 M + bw + 8, y, bw, 44);
        y += 52;
        g_hUpdateCheck = MkButton(c, L"Проверить обновления",
                                  IDC_UPDATE_CHECK, M, y, bw, 44);
        // v2.6.9: download beside the check; the release page
        // stays below as the manual choice.
        g_hUpdateDownload = MkButton(c, L"Скачать и обновить",
                                     IDC_UPDATE_DOWNLOAD,
                                     M + bw + 8, y, bw, 44);
        y += 52;
        g_hUpdateWhatsNew = MkButton(c, L"Что нового",
                                     IDC_UPDATE_WHATSNEW, M, y, bw, 44);
        g_hUpdateOpen = MkButton(c, L"Открыть страницу релиза",
                                 IDC_UPDATE_OPEN, M + bw + 8, y, bw, 44);
        y += 52;
        g_hUpdateAuto = MkCheck(c, L"Проверять обновления при запуске",
                                IDC_UPDATE_AUTO, M, y, CW); y += 44;
        std::wstring ini2 = ExeDir() + L"\\lunacontrol.ini";
        int autoUpd = (int)GetPrivateProfileIntW(
            L"update", L"check_on_startup", 0, ini2.c_str());
        SendMessageW(g_hUpdateAuto, BM_SETCHECK,
                     autoUpd ? BST_CHECKED : BST_UNCHECKED, 0);
        LoadSavedChangelog();
        RefreshUpdateButtons();
    }
    {   // v2.7.2 self-check: startup + manual re-run
        y += 8;
        MkButton(c, L"Проверить всё (самопроверка)", IDC_SELFCHECK,
                 M, y, CW, 44);
        y += 52;
        // v2.7.4: per-error description lines under the
        // summary; v2.7.5: height fits the text in layout,
        // 200 here is only the base rect delta reference.
        g_hSelfCheckInfo = MkStatic(c, L"Самопроверка: ещё не запускалась",
                                    M, y, CW, 200, g_font);
        UnregisterLabel(g_hSelfCheckInfo); // dynamic text, own refresh
        y += 204;
        // v2.7.6: firmware needs administrator rights. The
        // button is always visible so the way out is
        // findable; enabled only while unelevated.
        g_hRestartAdmin = MkButton(c, L"Перезапустить от администратора",
                                   IDC_RESTART_ADMIN, M, y, CW, 44);
        EnableWindow(g_hRestartAdmin, !IsUserAnAdmin());
        y += 52;
    }
    {   // v2.5.0 feedback: users who found the program elsewhere
        y += 8;
        MkStatic(c, L"Обратная связь", M, y, CW, 24, g_fontBold); y += 28;
        MkStatic(c, L"Нашёл программу не на GitHub? Вопросы, ошибки и идеи — пиши разработчику",
                 M, y, CW, 48, g_font); y += 52;
        int bw = (CW - 8) / 2;
        MkButton(c, L"Telegram разработчика", IDC_FEEDBACK_TG, M, y, bw, 44);
        MkButton(c, L"GitHub проекта", IDC_FEEDBACK_GH,
                 M + bw + 8, y, bw, 44);
        y += 52;
    }

    g_contentH = y + 4; // last note bottom + small padding (v1.7)
    ScrollTo(0);

    // Status pinned to the bottom.
    g_hHint = MkStatic(hwnd, L"Ctrl+Alt+C — показать/скрыть · Esc — скрыть · Ctrl+Alt+Q — выход",
             M, H - 104, CW, 22, g_font);
    // v2.2.6: 72px = 3 bold lines, long statuses no longer clip.
    g_hStatus = MkStatic(hwnd, L"Готово", M, H - 78, CW, 72, g_fontBold);
    CaptureBaseRects(hwnd);
    AppearanceSyncLabels();
    ApplyAppearanceLayout();
}
// Test header cards: text is "label\nvalue", updated only
// when it actually changes so the 1 s stats tick does not
// repaint six plates every second for nothing.
static void SetHeaderCard(int idx, const std::wstring& label,
                          const std::wstring& value) {
    if (idx < 0 || idx >= 6 || !g_hHeaderCard[idx]) return;
    std::wstring s = label + L"\n" + value;
    wchar_t cur[160] = {};
    GetWindowTextW(g_hHeaderCard[idx], cur, 160);
    if (s != cur) {
        SetWindowTextW(g_hHeaderCard[idx], s.c_str());
        InvalidateRect(g_hHeaderCard[idx], nullptr, TRUE);
    }
}
static bool IsHeaderCard(HWND h) {
    for (int i = 0; i < 6; i++)
        if (h == g_hHeaderCard[i]) return true;
    return false;
}
// Card plate in tile style: opaque COL_BTN fill (never the
// keyed COL_BG, so panel transparency leaves cards solid
// like buttons and only the gaps between them go see-through),
// border, muted label line, bold value line. Value font
// shrinks to fit (battery state text on a narrow panel).
static void DrawHeaderCard(const DRAWITEMSTRUCT* di) {
    HDC dc = di->hDC;
    RECT rc = di->rcItem;
    FillRect(dc, &rc, PanelBgBrush()); // corners = panel bg
    COLORREF fill = COL_BTN == COL_BG ? COL_BTN_HI : COL_BTN;
    if (fill == COL_BG) fill = MixCol(COL_BG, COL_ACCENT, 0.25);
    HBRUSH br = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, 1, COL_BORDER);
    HGDIOBJ oldBr = SelectObject(dc, br);
    HGDIOBJ oldPen = SelectObject(dc, pen);
    RoundRect(dc, rc.left, rc.top, rc.right, rc.bottom, 10, 10);
    SelectObject(dc, oldBr); SelectObject(dc, oldPen);
    DeleteObject(br); DeleteObject(pen);
    wchar_t text[160] = {};
    GetWindowTextW(di->hwndItem, text, 160);
    wchar_t* nl = wcschr(text, L'\n');
    std::wstring label = nl ? std::wstring(text, nl) : text;
    std::wstring value = nl ? std::wstring(nl + 1) : L"";
    SetBkMode(dc, TRANSPARENT);
    int midY = rc.top + (rc.bottom - rc.top) / 2;
    RECT r1{rc.left + 4, rc.top + 4, rc.right - 4, midY + 2};
    RECT r2{rc.left + 4, midY, rc.right - 4, rc.bottom - 4};
    SelectObject(dc, g_font);
    SetTextColor(dc, COL_MUTED);
    DrawTextW(dc, label.c_str(), -1, &r1,
              DT_CENTER | DT_VCENTER | DT_SINGLELINE |
              DT_END_ELLIPSIS);
    HFONT useFont = g_fontBold, tmpFont = nullptr;
    {
        HGDIOBJ oldF = SelectObject(dc, g_fontBold);
        SIZE sz{};
        GetTextExtentPoint32W(dc, value.c_str(),
                              (int)value.size(), &sz);
        int avail = (rc.right - rc.left) - 10;
        if (sz.cx > avail && avail > 20 && sz.cx > 0) {
            int px = PanelFontPx() * avail / sz.cx;
            if (px < 9) px = 9;
            tmpFont = CreateFontW(-px, 0, 0, 0, FW_SEMIBOLD,
                0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                DEFAULT_PITCH, L"Segoe UI");
            if (tmpFont) useFont = tmpFont;
        }
        SelectObject(dc, oldF);
    }
    SelectObject(dc, useFont);
    SetTextColor(dc, COL_TEXT);
    DrawTextW(dc, value.c_str(), -1, &r2,
              DT_CENTER | DT_VCENTER | DT_SINGLELINE |
              DT_END_ELLIPSIS);
    if (tmpFont) DeleteObject(tmpFont);
}
static void DrawButton(const DRAWITEMSTRUCT* di) {
    HWND h = di->hwndItem;
    int id = GetDlgCtrlID(h);
    bool pressed = (di->itemState & ODS_SELECTED) != 0;
    bool highlight = false;
    const long modes[4] = {MODE_QUIET, MODE_BALANCED, MODE_PERF, MODE_CUSTOM};
    const int ids[4] = {IDC_MODE_QUIET, IDC_MODE_BALANCED, IDC_MODE_PERF, IDC_MODE_CUSTOM};
    for (int i = 0; i < 4; i++) if (id == ids[i] && g_curMode == modes[i]) highlight = true;
    for (int i = 0; i < 4; i++)
        if (id == IDC_RES0 + i && g_curResW == RES_LIST[i][0] && g_curResH == RES_LIST[i][1])
            highlight = true;
    if (id >= IDC_GP_VIB0 && id < IDC_GP_VIB0 + 4 && id - IDC_GP_VIB0 == g_gp.vib) highlight = true;
    if (id >= IDC_GP_COLOR0 && id < IDC_GP_COLOR0 + 6) {
        const int* col = GP_COLORS[id - IDC_GP_COLOR0];
        if (col[0] == g_gp.r && col[1] == g_gp.g && col[2] == g_gp.b) highlight = true;
    }
    if (id >= IDC_GP_LMODE0 && id < IDC_GP_LMODE0 + 4 && id - IDC_GP_LMODE0 + 1 == g_gp.lmode) highlight = true;
    if (id >= IDC_GP_TPVIB0 && id < IDC_GP_TPVIB0 + 4 && id - IDC_GP_TPVIB0 + 1 == g_gp.tpVib) highlight = true;
    if (id >= IDC_GP_SLEEP0 && id < IDC_GP_SLEEP0 + 6 &&
        GP_SLEEP_VALUES[id - IDC_GP_SLEEP0] == g_gp.sleepMin) highlight = true;
    if (id >= IDC_FPS0 && id < IDC_FPS0 + 8 &&
        FPS_VALUES[id - IDC_FPS0] == g_fpsLimit) highlight = true;
    if (id >= IDC_OV_LAYOUT0 && id < IDC_OV_LAYOUT0 + 3) {
        OvCfg oc = OvCfgCopy();
        int want = !oc.enabled ? 2 : OvEffectiveLayout(oc);
        if (id - IDC_OV_LAYOUT0 == want) highlight = true; // v2.9.0 top/left/off
    }
    if (id >= IDC_OV_PALETTE0 && id < IDC_OV_PALETTE0 + 5 &&
        id - IDC_OV_PALETTE0 == OvCfgCopy().palette) highlight = true;
    if (id >= IDC_OV_FSRC0 && id < IDC_OV_FSRC0 + 3 &&
        id - IDC_OV_FSRC0 == OvCfgCopy().frameSource) highlight = true;
    if (id >= IDC_OV_STYLE0 && id < IDC_OV_STYLE0 + 2 &&
        id - IDC_OV_STYLE0 == OvCfgCopy().style) highlight = true;
    if (id >= IDC_APP_THEME0 && id < IDC_APP_THEME0 + THEME_COUNT &&
        id - IDC_APP_THEME0 == g_theme) highlight = true;
    if (id >= IDC_START_SCREEN0 && id < IDC_START_SCREEN0 + 2 &&
        id - IDC_START_SCREEN0 == g_startScreen) highlight = true;
    if (id >= IDC_HEADER_STYLE0 && id < IDC_HEADER_STYLE0 + 2 &&
        id - IDC_HEADER_STYLE0 == g_headerStyle) highlight = true;
    if (id == IDC_LANG_RU && g_lang == 0) highlight = true;
    if (id == IDC_LANG_EN && g_lang == 1) highlight = true;
    if (TileIdActive(id)) highlight = true; // v2.4.8 blue = on
    if (id >= IDC_MACRO_MODE0 && id < IDC_MACRO_MODE0 + 3 &&
        id - IDC_MACRO_MODE0 == g_macroMode[g_macroSel]) highlight = true;
    if (id == IDC_HZ60 && g_curHz == 60) highlight = true;
    if (id == IDC_HZ144 && g_curHz == 144) highlight = true;
    if (g_calPhase == CAL_RUNNING && id == IDC_GP_CAL0 + g_calActive)
        highlight = true; // v1.9.8 running calibration = Stop button
    bool enabled = IsWindowEnabled(h);
    HDC dc = di->hDC;
    RECT rc = di->rcItem;
    FillRect(dc, &rc, PanelBgBrush()); // corners = panel bg
    COLORREF fill = !enabled ? COL_BG
        : highlight ? COL_ACCENT : (pressed ? COL_BTN_HI : COL_BTN);
    HBRUSH br = CreateSolidBrush(fill);
    bool navFoc = (h == g_navFocus);
    if (g_tilesEditing && id == IDC_TILE0 + g_tileSel) navFoc = true;
    HPEN pen = CreatePen(PS_SOLID, navFoc ? 3 : 1,
        !enabled ? COL_BORDER
                 : (highlight || navFoc) ? COL_ACCENT : COL_BORDER);
    HGDIOBJ oldBr = SelectObject(dc, br);
    HGDIOBJ oldPen = SelectObject(dc, pen);
    RoundRect(dc, rc.left, rc.top, rc.right, rc.bottom, 10, 10);
    SelectObject(dc, oldBr); SelectObject(dc, oldPen);
    DeleteObject(br); DeleteObject(pen);
    wchar_t text[64] = {};
    GetWindowTextW(h, text, 64);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, !enabled ? COL_MUTED
                 : highlight ? COL_ONACCENT : COL_TEXT);
    // v1.7: shrink button font if the label does not fit the
    // cell (theme grid «Фиолетовая» etc. clipped at big scale).
    HFONT useFont = g_font, tmpFont = nullptr;
    {
        HGDIOBJ oldF = SelectObject(dc, g_font);
        SIZE sz{}; GetTextExtentPoint32W(dc, text, (int)wcslen(text), &sz);
        int avail = (rc.right - rc.left) - 10;
        if (sz.cx > avail && avail > 20 && sz.cx > 0) {
            int px = PanelFontPx() * avail / sz.cx;
            if (px < 9) px = 9;
            tmpFont = CreateFontW(-px, 0, 0, 0, FW_NORMAL, 0, 0, 0,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
            if (tmpFont) useFont = tmpFont;
        }
        SelectObject(dc, oldF);
    }
    SelectObject(dc, useFont);
    if (id >= IDC_TILE0 && id < IDC_TILE0 + TILE_MAX) {
        // v2.4.8 tile: name line + smaller state line.
        wchar_t* nl = wcschr(text, L'\n');
        std::wstring name = nl ? std::wstring(text, nl) : text;
        std::wstring state = nl ? std::wstring(nl + 1) : L"";
        int midY = rc.top + (rc.bottom - rc.top) / 2;
        RECT r1{rc.left + 4, rc.top + 6, rc.right - 4, midY + 4};
        RECT r2{rc.left + 4, midY + 2, rc.right - 4, rc.bottom - 4};
        DrawTextW(dc, name.c_str(), -1, &r1,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        SetTextColor(dc, !enabled ? COL_MUTED
                     : highlight ? COL_ONACCENT : COL_MUTED);
        DrawTextW(dc, state.c_str(), -1, &r2,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    } else {
        DrawTextW(dc, text, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    if (tmpFont) DeleteObject(tmpFont);
}

// ---------- gamepad stick navigation (v1.3) ----------
// XInput polled only while panel visible. Left stick / D-pad moves
// focus spatially, stick X adjusts sliders or moves in row, A clicks,
// B hides panel, LB/RB jump between sections.
struct XI_GAMEPAD { WORD wButtons; BYTE bLT, bRT; SHORT sLX, sLY, sRX, sRY; };
struct XI_STATE { DWORD dwPacket; XI_GAMEPAD g; };
typedef DWORD (WINAPI *PFN_XInputGetState)(DWORD, XI_STATE*);
static PFN_XInputGetState pXInputGetState = nullptr;
static bool g_navInit = false, g_navConnected = false;
static bool g_navConnectedFwd() { return g_navConnected; }
static WORD g_navPrevButtons = 0;
static DWORD g_navNextRepeat = 0;
static int g_navRepeatDir = 0;
enum { XI_DPAD_UP=0x0001, XI_DPAD_DOWN=0x0002, XI_DPAD_LEFT=0x0004,
       XI_DPAD_RIGHT=0x0008, XI_LB=0x0100, XI_RB=0x0200,
       XI_A=0x1000, XI_B=0x2000 };
static void NavLoadXInput() {
    if (g_navInit) return; g_navInit = true;
    const wchar_t* dlls[] = {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"};
    for (auto d : dlls) {
        HMODULE m = LoadLibraryW(d);
        if (!m) continue;
        pXInputGetState = (PFN_XInputGetState)GetProcAddress(m, "XInputGetState");
        if (pXInputGetState) { Log("nav: XInput loaded %s", ToUtf8(d).c_str()); return; }
    }
    Log("nav: XInput not available");
}
// v1.8.5: XInput presence for gamepad-mode detection (slot 0).
static bool NavXInputConnected() {
    NavLoadXInput();
    if (!pXInputGetState) return false;
    XI_STATE st{};
    return pXInputGetState(0, &st) == ERROR_SUCCESS;
}
// ---------- stale RTSS text-slot cleanup ----------
// The RTSS text panel was removed by Alexander's decision
// (2027-01-01): the ordinary panel behaviour over exclusive
// fullscreen is preferred. This only clears a LunaControl slot
// left behind by that test or a crashed copy, once at startup.
// It never opens a panel, writes text, or touches a game.
static void RtssStaleOsdClear(const char* why) {
    HANDLE h = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE,
                                "RTSSSharedMemoryV2");
    if (!h) return; // RTSS absent: nothing stale to clear
    uint8_t* base = (uint8_t*)MapViewOfFile(
        h, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (!base) { CloseHandle(h); return; }
    auto u32 = [&](size_t off) {
        uint32_t v; memcpy(&v, base + off, 4); return v;
    };
    uint32_t sig = u32(0), version = u32(4);
    uint32_t entrySize = u32(20), arrOffset = u32(24);
    uint32_t arrSize = u32(28);
    bool plausible = sig == 0x52545353u && // 'RTSS'
        version >= 0x00020000u &&
        entrySize >= 512 && entrySize <= 4u * 1024 * 1024 &&
        arrSize >= 2 && arrSize <= 1024 &&
        arrOffset >= 40 && arrOffset <= 64u * 1024 * 1024;
    if (plausible) {
        for (uint32_t i = 1; i < arrSize; i++) {
            uint8_t* entry = base + arrOffset +
                             (size_t)i * entrySize;
            size_t n = 0;
            while (n < 256 && entry[256 + n]) n++;
            if (n != 11 || memcmp(entry + 256, "LunaControl", 11))
                continue;
            bool locked = true;
            if (version >= 0x0002000eu) {
                volatile long* busy =
                    (volatile long*)(base + 36);
                locked = _interlockedbittestandset(busy, 0) == 0;
            }
            if (locked) {
                memset(entry, 0, 256);       // szOSD
                memset(entry + 256, 0, 256); // szOSDOwner
                if (version >= 0x00020007u &&
                    entrySize >= 512 + 4096)
                    memset(entry + 512, 0, 4096); // szOSDEx
                if (version >= 0x0002000eu)
                    InterlockedExchange(
                        (volatile long*)(base + 36), 0);
                InterlockedIncrement((volatile long*)(base + 32));
                Log("stale RTSS text slot cleared (%s): slot=%u version=0x%08X",
                    why, i, version);
            } else {
                Log("stale RTSS text slot busy (%s): slot=%u version=0x%08X, left untouched",
                    why, i, version);
            }
            break;
        }
    }
    UnmapViewOfFile(base);
    CloseHandle(h);
}

struct NavItem { HWND h; RECT r; bool canvas; };
static std::vector<NavItem> NavItems() {
    std::vector<NavItem> v;
    auto add = [&](HWND parent, bool canvas) {
        for (HWND ch = GetWindow(parent, GW_CHILD); ch; ch = GetWindow(ch, GW_HWNDNEXT)) {
            if (!IsWindowVisible(ch) || !IsWindowEnabled(ch)) continue;
            wchar_t cls[32] = {}; GetClassNameW(ch, cls, 32);
            bool btn = wcscmp(cls, L"Button") == 0;
            bool trk = wcscmp(cls, TRACKBAR_CLASSW) == 0;
            // v2.1.3: profile name Edit is stick-focusable too
            bool edt = wcscmp(cls, L"Edit") == 0;
            if (!btn && !trk && !edt) continue;
            RECT r; GetWindowRect(ch, &r);
            POINT tl{r.left, r.top}; ScreenToClient(parent, &tl);
            v.push_back({ch, {tl.x, tl.y, tl.x + r.right - r.left, tl.y + r.bottom - r.top}, canvas});
        }
    };
    if (g_hCanvas) add(g_hCanvas, true);
    add(g_hwnd, false); // close button
    std::sort(v.begin(), v.end(), [](const NavItem& a, const NavItem& b) {
        if (a.canvas != b.canvas) return a.canvas > b.canvas;
        if (abs(a.r.top - b.r.top) > 8) return a.r.top < b.r.top;
        return a.r.left < b.r.left;
    });
    return v;
}
static void NavEnsureVisible(const NavItem& it) {
    if (!it.canvas) return;
    int top = it.r.top, bot = it.r.bottom;
    if (top < g_scrollPos + 4) ScrollTo(top - 8);
    else if (bot > g_scrollPos + g_viewH - 4) ScrollTo(bot - g_viewH + 8);
}
static void NavSetFocus(const NavItem& it, const char* why) {
    HWND prev = g_navFocus;
    g_navFocus = it.h;
    NavEnsureVisible(it);
    SetFocus(it.h);
    if (prev && IsWindow(prev)) InvalidateRect(prev, nullptr, TRUE);
    InvalidateRect(it.h, nullptr, TRUE);
    if (g_hCanvas && (it.h == g_hProfNameEdit || prev == g_hProfNameEdit))
        InvalidateRect(g_hCanvas, nullptr, FALSE); // edit focus border
    static DWORD lastLog = 0; DWORD now = GetTickCount();
    if (now - lastLog > 1000) { lastLog = now;
        Log("nav focus id=%d (%s)", GetDlgCtrlID(it.h), why); }
}
static void NavMove(int dx, int dy) {
    auto items = NavItems();
    if (items.empty()) return;
    const NavItem* cur = nullptr;
    for (auto& it : items) if (it.h == g_navFocus) cur = &it;
    if (!cur) { NavSetFocus(items[0], "first"); return; }
    // v2.4.8: left/right on a tile in edit mode changes its
    // function instead of moving focus.
    if (dx != 0 && dy == 0 && g_tilesEditing) {
        int cid = GetDlgCtrlID(cur->h);
        if (cid >= IDC_TILE0 && cid < IDC_TILE0 + TILE_MAX) {
            g_tileSel = cid - IDC_TILE0;
            TileCycleFunc(g_tileSel, dx);
            return;
        }
    }
    // Left/right on slider adjusts it.
    if (dx != 0 && dy == 0) {
        wchar_t cls[32] = {}; GetClassNameW(cur->h, cls, 32);
        if (wcscmp(cls, TRACKBAR_CLASSW) == 0) {
            int lo = (int)SendMessageW(cur->h, TBM_GETRANGEMIN, 0, 0);
            int hi = (int)SendMessageW(cur->h, TBM_GETRANGEMAX, 0, 0);
            int step = (hi - lo) / 20; if (step < 1) step = 1;
            // v2.9.0 RSR/RIS: driver step can exceed the nav
            // step (RIS 10); moving less would snap back.
            int lineStep = (int)SendMessageW(cur->h, TBM_GETLINESIZE, 0, 0);
            if (lineStep > step) step = lineStep;
            int val = SliderVal(cur->h) + dx * step;
            if (val < lo) val = lo; if (val > hi) val = hi;
            SendMessageW(cur->h, TBM_SETPOS, TRUE, val);
            Log("nav slider id=%d val=%d", GetDlgCtrlID(cur->h), val);
            SendMessageW(g_hwnd, WM_HSCROLL, MAKELONG(TB_ENDTRACK, 0), (LPARAM)cur->h);
            return;
        }
    }
    int cx = (cur->r.left + cur->r.right) / 2, cy = (cur->r.top + cur->r.bottom) / 2;
    const NavItem* best = nullptr; long bestScore = LONG_MAX;
    for (auto& it : items) {
        if (it.h == cur->h || it.canvas != cur->canvas) continue;
        int ix = (it.r.left + it.r.right) / 2, iy = (it.r.top + it.r.bottom) / 2;
        int ddx = ix - cx, ddy = iy - cy;
        long score;
        if (dy != 0) {
            if ((dy > 0 && ddy <= 4) || (dy < 0 && ddy >= -4)) continue;
            // v1.9.7: vertical distance dominates; horizontal is
            // only a tiebreak. Old score |dy|*2+|dx| skipped the
            // narrow left-offset EPP slider when moving down from
            // the section arrow at the right edge: the next
            // section arrow (same x, farther down) scored better.
            score = labs(ddy) * 16 + labs(ddx);
        } else {
            if ((dx > 0 && ddx <= 4) || (dx < 0 && ddx >= -4)) continue;
            if (labs(ddy) > 30) continue; // same row only
            score = labs(ddx) * 2 + labs(ddy);
        }
        if (score < bestScore) { bestScore = score; best = &it; }
    }
    if (best) NavSetFocus(*best, dy ? "vertical" : "horizontal");
    else if (dy != 0) { // wrap to first/last canvas item
        std::vector<NavItem> cv;
        for (auto& it : items) if (it.canvas) cv.push_back(it);
        if (!cv.empty()) NavSetFocus(dy > 0 ? cv.front() : cv.back(), "wrap");
    }
}
static void NavJumpSection(int dir) {
    // v1.8: jump between collapsible section headers, focus arrow.
    if (g_sections.empty() || !g_hCanvas) return;
    std::vector<int> heads;
    for (auto& si : g_sections) {
        RECT r; GetWindowRect(si.header, &r);
        POINT tl{r.left, r.top}; ScreenToClient(g_hCanvas, &tl);
        heads.push_back(tl.y);
    }
    int curY = g_scrollPos;
    if (g_navFocus) { RECT r; GetWindowRect(g_navFocus, &r);
        POINT tl{r.left, r.top}; ScreenToClient(g_hCanvas, &tl); curY = tl.y; }
    int target = -1;
    if (dir > 0) { for (size_t i = 0; i < heads.size(); i++)
        if (heads[i] > curY + 30) { target = (int)i; break; } }
    else { for (int i = (int)heads.size() - 1; i >= 0; i--)
        if (heads[i] < curY - 30) { target = i; break; } }
    if (target < 0) target = dir > 0 ? 0 : (int)heads.size() - 1;
    ScrollTo(heads[target] - 4);
    NavItem it{g_sections[target].arrow, {}, true};
    RECT r; GetWindowRect(it.h, &r);
    POINT tl{r.left, r.top}; ScreenToClient(g_hCanvas, &tl);
    it.r = {tl.x, tl.y, tl.x + (r.right - r.left), tl.y + (r.bottom - r.top)};
    NavSetFocus(it, "section");
}
// v2.0.0 gamepad test readout (item 6). XInput buttons/sticks/
// triggers live; Legion L/R from the HID listener atomic;
// v2.2.0: Y1..M3 are read from vendor HID reports by the
// listener (macro trigger).
static void GpTestRender(const XI_STATE* st, bool conn) {
    if (!g_hGpTestInfo || !IsWindowVisible(g_hGpTestInfo)) return;
    static DWORD last = 0;
    DWORD now = GetTickCount();
    if (now - last < 50) return; // ~20 Hz
    last = now;
    wchar_t b[640];
    if (!conn || !st) {
        swprintf(b, 640, L"%s", T(L"Геймпад не подключён (XInput)"));
    } else {
        WORD w = st->g.wButtons;
        auto m = [&](WORD bit) { return (w & bit) ? L"●" : L"○"; };
        int lx = (int)(st->g.sLX * 100.0 / 32767), ly = (int)(st->g.sLY * 100.0 / 32767);
        int rx = (int)(st->g.sRX * 100.0 / 32767), ry = (int)(st->g.sRY * 100.0 / 32767);
        int lo = (int)(sqrt((double)lx * lx + ly * ly) + 0.5);
        int ro = (int)(sqrt((double)rx * rx + ry * ry) + 0.5);
        LONG leg = g_legionBtnAtomic;
        swprintf(b, 640,
            L"%sA %sB %sX %sY  %sLB %sRB %sL3 %sR3\n"
            L"D-pad %s↑ %s↓ %s← %s→  %sView %sMenu\n"
            L"LT %d%%   RT %d%%\n"
            L"L: x %+d%%  y %+d%%  %s %d%%\n"
            L"R: x %+d%%  y %+d%%  %s %d%%\n"
            L"Legion %sL %sR\n%s\n%s",
            m(0x1000), m(0x2000), m(0x4000), m(0x8000),
            m(XI_LB), m(XI_RB), m(0x0040), m(0x0080),
            m(XI_DPAD_UP), m(XI_DPAD_DOWN), m(XI_DPAD_LEFT), m(XI_DPAD_RIGHT),
            m(0x0020), m(0x0010),
            st->g.bLT * 100 / 255, st->g.bRT * 100 / 255,
            lx, ly, T(L"смещение"), lo,
            rx, ry, T(L"смещение"), ro,
            (leg & 1) ? L"●" : L"○", (leg & 2) ? L"●" : L"○",
            T(L"Y1/Y2/Y3/M2/M3: читаются из HID-отчётов (макросы)"),
            T(L"Гироскоп: сырые оси в HID-отчётах (гироскоп-мышь ниже)"));
    }
    SetWindowTextW(g_hGpTestInfo, b);
    InvalidateRect(g_hGpTestInfo, nullptr, TRUE);
}
static void OpenTabTip(const char* why) {
    const wchar_t* tabtip =
        L"C:\\Program Files\\Common Files\\microsoft shared\\ink\\TabTip.exe";
    HINSTANCE r = ShellExecuteW(nullptr, L"open", tabtip, nullptr,
                                nullptr, SW_SHOWNORMAL);
    Log("TabTip open (%s) result=%lld err=%lu", why,
        (long long)(INT_PTR)r, (INT_PTR)r > 32 ? 0 : GetLastError());
}
static void NavPoll() {
    if (!IsWindowVisible(g_hwnd)) return;
    NavLoadXInput();
    if (!pXInputGetState) return;
    XI_STATE st{};
    DWORD err = pXInputGetState(0, &st);
    bool conn = err == ERROR_SUCCESS;
    if (conn != g_navConnected) {
        g_navConnected = conn;
        Log("nav: gamepad %s", conn ? "connected, stick navigation on" : "disconnected");
        if (g_hHint) SetWindowTextW(g_hHint, conn
            ? T(L"Стик — навигация · A — выбрать · B — назад · LB/RB — разделы")
            : T(L"Ctrl+Alt+C — показать/скрыть · Esc — скрыть · Ctrl+Alt+Q — выход"));
        if (conn && !g_navFocus) { auto items = NavItems();
            if (!items.empty()) NavSetFocus(items[0], "connect"); }
    }
    GpTestRender(&st, conn); // v2.0.0 live test readout
    if (!conn) return;
    WORD btn = st.g.wButtons;
    WORD edge = btn & ~g_navPrevButtons;
    // v2.1.3: while renaming via touch keyboard, stick/buttons do
    // not navigate; B returns to navigation (panel stays open).
    if (g_profNameEditing) {
        if (edge & XI_B) {
            g_profNameEditing = false;
            Log("nav B exit profile name editing");
            SetStatus(T(L"Имя профиля: A — клавиатура, B или Esc — назад к навигации"));
            if (g_hProfNameEdit) SetFocus(g_hProfNameEdit);
        }
        return;
    }
    g_navPrevButtons = btn;
    if (WhatsNewWindowVisible()) { // v2.9.0 what's new window
        if (edge & XI_B) {
            Log("nav B close whatsnew");
            WhatsNewCloseWindow("gamepad B");
            return;
        }
        const int WNDZ = 11468;
        static DWORD lastWhatsNewScroll = 0;
        DWORD nowScroll = GetTickCount();
        if (nowScroll - lastWhatsNewScroll >= 90) {
            if (st.g.sLY > WNDZ || (btn & XI_DPAD_UP)) {
                WhatsNewNavScroll(-3); lastWhatsNewScroll = nowScroll;
            } else if (st.g.sLY < -WNDZ || (btn & XI_DPAD_DOWN)) {
                WhatsNewNavScroll(3); lastWhatsNewScroll = nowScroll;
            } else if (st.g.sRY > WNDZ) {
                WhatsNewNavScroll(-3); lastWhatsNewScroll = nowScroll;
            } else if (st.g.sRY < -WNDZ) {
                WhatsNewNavScroll(3); lastWhatsNewScroll = nowScroll;
            }
        }
        return; // panel navigation paused while reading
    }
    if (g_calPhase == CAL_RUNNING) { // v1.9.8
        if (edge & XI_A) {
            if (g_navFocus && IsWindow(g_navFocus) &&
                (g_navFocus == g_hCalCancel ||
                 (g_calActive >= 0 &&
                  g_navFocus == g_hCalBtn[g_calActive]))) {
                Log("nav A click calibration id=%d",
                    GetDlgCtrlID(g_navFocus));
                SendMessageW(g_navFocus, BM_CLICK, 0, 0);
            }
        } else if (edge & XI_B) {
            Log("nav B cancel calibration");
            CalCancel();
        }
        return; // stick/D-pad/LB/RB ignored until Stop/Cancel
    }
    if (edge & XI_A) {
        if (g_navFocus && IsWindow(g_navFocus)) {
            wchar_t cls[32] = {}; GetClassNameW(g_navFocus, cls, 32);
            if (wcscmp(cls, L"Button") == 0) {
                Log("nav A click id=%d", GetDlgCtrlID(g_navFocus));
                SendMessageW(g_navFocus, BM_CLICK, 0, 0);
            } else if (g_navFocus == g_hProfNameEdit) {
                // v2.1.3: A on rename field = edit + touch keyboard
                g_profNameEditing = true;
                SetFocus(g_hProfNameEdit);
                SendMessageW(g_hProfNameEdit, EM_SETSEL, 0, -1);
                OpenTabTip("nav A profile name");
                SetStatus(T(L"Редактирование имени: B или Esc — назад к навигации"));
                Log("nav A edit profile name");
            }
        }
        return;
    }
    if (edge & XI_B) { Log("nav B hide panel"); HidePanelRestoreFg("nav B"); return; }
    if (edge & XI_LB) { NavJumpSection(-1); return; }
    if (edge & XI_RB) { NavJumpSection(1); return; }
    const int DZ = 11468; // 0.35 * 32767
    int dx = 0, dy = 0;
    if (st.g.sLY > DZ || (btn & XI_DPAD_UP)) dy = -1;
    else if (st.g.sLY < -DZ || (btn & XI_DPAD_DOWN)) dy = 1;
    else if (st.g.sLX > DZ || st.g.sRX > DZ || (btn & XI_DPAD_RIGHT)) dx = 1;
    else if (st.g.sLX < -DZ || st.g.sRX < -DZ || (btn & XI_DPAD_LEFT)) dx = -1;
    int dir = dy ? dy * 2 : dx;
    DWORD now = GetTickCount();
    if (dir == 0) { g_navRepeatDir = 0; return; }
    if (dir != g_navRepeatDir) {
        g_navRepeatDir = dir;
        g_navNextRepeat = now + 350;
        NavMove(dx, dy);
    } else if (now >= g_navNextRepeat) {
        g_navNextRepeat = now + 120;
        NavMove(dx, dy);
    }
}

// v2.1.3: plain SetForegroundWindow often fails when the panel is
// summoned over a game (foreground-lock rules), leaving the game
// as foreground window: it keeps reacting to sticks/buttons while
// the user navigates the panel. AttachThreadInput to the current
// foreground thread lifts the restriction. Note: games that poll
// XInput directly still see the pad regardless of focus; blocking
// that needs a filter driver (HidHide), deliberately not done.
static void ForcePanelForeground(const char* why) {
    HWND fgBefore = GetForegroundWindow();
    LogWindowSnapshot("panel foreground before", why, fgBefore);
    bool ok = FocusWindowReliable(g_hwnd, why, true, false);
    if (g_navFocus && IsWindow(g_navFocus) &&
        IsWindowVisible(g_navFocus))
        SetFocus(g_navFocus);
    else
        SetFocus(g_hwnd);
    SyncPanelPlate(why);
    LogWindowSnapshot("panel foreground after", why,
                      GetForegroundWindow());
    if (!ok) ScheduleFocusRetry(g_hwnd, fgBefore, why);
    else CancelFocusRetry(why);
}
static void TogglePanel() {
    if (IsWindowVisible(g_hwnd)) {
        g_profNameEditing = false;
        if (WhatsNewWindowVisible()) WhatsNewCloseWindow("panel hide");
        HidePanelRestoreFg("toggle panel");
    } else {
        HWND fg = GetForegroundWindow();
        if (fg && fg != g_hwnd && !IsChild(g_hwnd, fg)) {
            g_lastFg = fg;
        }
        bool openedOverD3dFullscreen =
            fg && fg != g_hwnd && !IsChild(g_hwnd, fg) &&
            strcmp(WindowModeForLog(fg), "d3d-fullscreen") == 0;
        LogWindowSnapshot("panel open foreground", "toggle panel", fg);
        ApplyPanelTransparency("panel show ordinary");
        DockPanelRight("panel show"); // v2.6.0
        ApplyStartScreen("panel show"); // test
        // Ordinary panel window: over exclusive fullscreen
        // the game minimises on focus steal and the close
        // path restores its focus (Alexander's chosen
        // behaviour; no RTSS text panel).
        {
            LONG_PTR ex = GetWindowLongPtrW(g_hwnd, GWL_EXSTYLE);
            LONG_PTR nex = ex & ~(LONG_PTR)WS_EX_NOACTIVATE;
            if (nex != ex) {
                SetWindowLongPtrW(g_hwnd, GWL_EXSTYLE, nex);
                SetWindowPos(g_hwnd, nullptr, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER |
                             SWP_NOACTIVATE | SWP_FRAMECHANGED);
            }
        }
        BOOL prev = ShowWindow(g_hwnd, SW_SHOW);
        Log("panel show: showWindowPrev=%d visibleNow=%d foreground=%p exe=%s mode=%s",
            prev ? 1 : 0, IsWindowVisible(g_hwnd) ? 1 : 0,
            (void*)GetForegroundWindow(),
            ToUtf8(WindowExeForLog(GetForegroundWindow()).c_str()).c_str(),
            WindowModeForLog(GetForegroundWindow()));
        OvReassertTopmost("panel open");
        ForcePanelForeground("toggle panel");
        RedrawWindow(g_hwnd, nullptr, nullptr,
                     RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
        RefreshStats();
        SyncLimitSlidersToMode(g_curMode, "panel show");
        RefreshDisplaySection();
        RefreshFpsSection();
        RefreshGamepadSection();
        RefreshSystemSection();
        RefreshProfilesSection();
        SyncThreadsUi("panel show");
        RefreshAutoProfileUi();
        RefreshSessionsUi();
            OvRefreshUi();
        TilesRefresh(); // v2.4.8 state on panel open
        if (openedOverD3dFullscreen)
            SetStatus(T(L"Exclusive fullscreen: игра свёрнута. Безрамочный режим — панель поверх игры, но RSR профиля может мигать; без мигания надёжнее FSR игры."));
        if (g_whatsNewPending)
            WhatsNewMaybeShowAfterUpdate("panel show");
    }
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE: {
            RECT rc; GetClientRect(hwnd, &rc);
            // v1.7.2: base layout is ALWAYS built at the unscaled
            // width setting. Building it at the effective (scaled)
            // window width and capturing that as base double-counted
            // the scale: starting at 80% then switching to 100%
            // stretched controls ~27% wider than the font.
            BuildLayout(hwnd, g_panelWidth, rc.bottom);
            SetTimer(hwnd, 1, 1000, nullptr);
            SetTimer(hwnd, 9, 20, nullptr); // gamepad nav poll
            SetTimer(hwnd, 10, 2000, nullptr); // v1.8.5 controller presence poll
            SetTimer(hwnd, 12, 2000, nullptr); // v1.9.3 auto profile watcher
            SetTimer(hwnd, 14, 1000, nullptr); // v2.3.0 session recorder
            return 0;
        }
        case WM_TIMER:
            if (wp == 17) { FocusRetryTick(); return 0; } // test: fullscreen focus retry
            if (wp == 16) { VibPreviewTick(); return 0; } // v2.9.0
            if (wp == 9) { NavPoll(); return 0; }
            if (wp == 11) { // v1.9.2 macro recording 10 s cap
                if (g_macroRecording &&
                    GetTickCount() - g_macroRecStart > 10000)
                    MacroRecordStop();
                return 0;
            }
            if (wp == 12) { AutoProfileTick(); return 0; } // v1.9.3
            if (wp == 14) { SessionTick(); return 0; } // v2.3.0
            if (wp == 13) { CalTick(); return 0; } // v1.9.8 calibration
            if (wp == 10) { // v1.8.5: detach/reattach/mode-switch
                if (IsWindowVisible(hwnd)) GpPresencePoll("timer");
                return 0;
            }
            if (wp == 1) { // 1 s stats
                GpSleepPeriodicTick(); // saved "never" refresh, gated inside
                if (IsWindowVisible(hwnd)) RefreshStats();
                else OvUpdateWmiCache();
            } else if (wp == 3) { // throttled brightness apply
                KillTimer(hwnd, 3);
                int val = SliderVal(g_hBright);
                HRESULT hr = WriteBrightness(val);
                if (FAILED(hr)) {
                    wchar_t b[128];
                    swprintf(b, 128, T(L"Ошибка яркости (hr %08lX) — см. лог"), (unsigned long)hr);
                    SetStatus(b);
                }
            } else if (wp == 5) { // debounced gamepad brightness
                KillTimer(hwnd, 5);
                GpApplyLightProfile();
            } else if (wp == 7) { // debounced left stick deadzone
                KillTimer(hwnd, 7);
                if (!GpApplyDeadzone(true, SliderVal(g_hGpDzL)))
                    SetStatus(T(L"Геймпад не найден — мёртвая зона не применена"));
            } else if (wp == 8) { // debounced right stick deadzone
                KillTimer(hwnd, 8);
                if (!GpApplyDeadzone(false, SliderVal(g_hGpDzR)))
                    SetStatus(T(L"Геймпад не найден — мёртвая зона не применена"));
            } else if (wp == 15) { // v2.6.0 display settle pass
                KillTimer(hwnd, 15);
                DockPanelRight("display settle");
                if (g_ovHwnd) PostMessageW(g_ovHwnd, WM_OV_APPLY, 0, 0);
                if (IsWindowVisible(hwnd))
                    ForcePanelForeground("display settle");
            } else if (wp == 4) { // debounced WM_DISPLAYCHANGE
                KillTimer(hwnd, 4);
                int w = 0, h = 0, hz = 0;
                bool changed = ReadDisplayMode(&w, &h, &hz) &&
                    (w != g_curResW || h != g_curResH || hz != g_curHz);
                if (changed) {
                    Log("display changed %dx%d@%d -> %dx%d@%d, re-dock",
                        g_curResW, g_curResH, g_curHz, w, h, hz);
                    g_curResW = w; g_curResH = h; g_curHz = hz;
                    RefreshDisplaySection();
                }
                // v2.6.0: re-dock UNCONDITIONALLY. The old gate
                // skipped it whenever the tile/section handler
                // had already stored the new mode in g_curRes,
                // leaving the panel half off-screen.
                DockPanelRight(changed ? "display change"
                                       : "display change (mode already stored)");
                if (g_ovHwnd) PostMessageW(g_ovHwnd, WM_OV_APPLY, 0, 0);
                if (IsWindowVisible(hwnd))
                    ForcePanelForeground("display change");
                // DPI/work area can settle after the mode does;
                // one more pass 1.5 s later, cheap and idempotent.
                SetTimer(hwnd, 15, 1500, nullptr);
            } else if (wp == 2) { // coalesced scroll tick
                KillTimer(hwnd, 2);
                g_scrollTimerOn = false;
                FlushPendingScroll();
            } else if (IsWindowVisible(hwnd)) RefreshStats();
            else OvUpdateWmiCache();
            return 0;
        case WM_DEVICECHANGE: {
            // v1.8.5: controllers detached/attached or switched
            // gamepad<->keyboard/mouse mode. Bursts debounced.
            static DWORD lastPoll = 0;
            DWORD now = GetTickCount();
            if (now - lastPoll >= 500) {
                lastPoll = now;
                GpPresencePoll("devicechange");
            }
            return TRUE;
        }
        case WM_DISPLAYCHANGE:
            // Debounce: real changes arrive in bursts; handle
            // once after 500 ms. v2.6.0: the handler re-docks
            // unconditionally (see timer 4).
            SetTimer(hwnd, 4, 500, nullptr);
            return 0;
        case WM_DPICHANGED:
            // v2.6.0: Windows scale changed (100/125/150/...).
            // Ignore the suggested rect; our dock recomputes
            // from the monitor work area in physical pixels.
            Log("dpi changed: %d (%d%%), re-dock scheduled",
                LOWORD(wp), LOWORD(wp) * 100 / 96);
            SetTimer(hwnd, 4, 300, nullptr);
            return 0;
        case WM_HOTKEY:
            if (wp == 1) TogglePanel();
            else if (wp == 2) { g_quitting = true; DestroyWindow(hwnd); }
            else if (wp == 3) OvCycleLayout("hotkey Ctrl+Alt+O");
            return 0;
        case WM_APP_TRAY:
            if (lp == WM_LBUTTONUP) TogglePanel();
            else if (lp == WM_RBUTTONUP) TrayMenu();
            return 0;
        case WM_APP_SELFCHECK: // v2.7.2 wp: 1 = re-dock panel
            if (wp == 1) DockPanelRight("selfcheck");
            SelfCheckRefreshUi();
            SelfCheckSignal(); // v2.7.4 no-op until check done
            return 0;
        case WM_APP_SLEEP_REAPPLY: // wp: 1 reopen, 2 wake
            InterlockedExchange(&g_gpSleepReapplyPending, 0);
            // Wake always rewrites (sleep may have reset the
            // setting); a plain reopen dedups vs startup.
            // No status line: this must not spam the footer.
            GpApplySavedSleep("reconnect", wp == 2);
            return 0;
        case WM_APP_UPDATE:
            OnUpdateResult((int)wp);
            return 0;
        case WM_APP_UPDATE_PROGRESS: { // v2.6.9 download percent
            wchar_t b[192];
            swprintf(b, 192, T(L"Скачиваю обновление %s: %d%%"),
                     g_updateTag.c_str(), (int)wp);
            SetStatus(b);
            return 0;
        }
        case WM_APP_UPDATE_DOWNLOAD: // v2.6.9 ready / failed
            OnUpdateDownloadResult((int)wp);
            return 0;
        case WM_APP_SHOW:
            if (!IsWindowVisible(hwnd)) TogglePanel();
            else ForcePanelForeground("show request");
            return 0;
        case WM_APP_MACRO_REC_STOP:
            if (wp == 1) MacroSyncUi(); // step added, refresh text
            else MacroRecordStop();
            return 0;
        case WM_APP_CAL_STATUS: // v2.0.0 A0 verdict from listener
            CalOnStatus((int)(wp & 0xFF), (int)((wp >> 8) & 0xFF),
                        (int)(lp & 0xFF), (int)((lp >> 8) & 0xFFFF));
            return 0;
        case WM_APP_LEGION:
            LegionDoAction((int)wp, (lp & (1 << 16)) != 0,
                           (DWORD)(lp & 0xFFFF));
            return 0;
        case WM_APP_MACRO_TRIGGER: { // v2.2.0 HID extra-button trigger
            int btn = (int)wp;
            int macroIdx = MacroIdxForRemapBtn(btn);
            static const char* names[5] = {"Y1","Y2","Y3","M2","M3"};
            Log("macro trigger: %s (HID) -> macro %d",
                (btn >= 0 && btn < 5) ? names[btn] : "?", macroIdx + 1);
            if (macroIdx >= 0) {
                char src[32];
                snprintf(src, sizeof(src), "HID %s",
                         (btn >= 0 && btn < 5) ? names[btn] : "?");
                MacroPlay(macroIdx, src, 1, btn);
            }
            return 0;
        }
        case WM_APP_WINDOW_CYCLE: // v2.3.1
            CycleWindow((int)(INT_PTR)wp, "button/macro");
            return 0;
        case WM_RTSS_EVENT: // v2.5.7 RTSS install/start
            RtssEvent((int)lp);
            return 0;
        case WM_COMMAND: {
            int id = LOWORD(wp);
            if (id != IDC_PROF_NAME_EDIT) // typing would spam the log
                Log("control command id=%d notify=%d", id, HIWORD(wp));
            if (id >= IDC_SECTION0 && id < IDC_SECTION0 + SECTION_COUNT) {
                ToggleSection(id - IDC_SECTION0); return 0;
            }
            if (id >= IDC_SECTION_HDR0 &&
                id < IDC_SECTION_HDR0 + SECTION_COUNT) {
                ToggleSection(id - IDC_SECTION_HDR0); return 0;
            }
            if (id >= IDC_TILE0 && id < IDC_TILE0 + TILE_MAX) {
                TileClicked(id - IDC_TILE0); return 0;
            }
            switch (id) {
                case IDC_TILE_ADD: TileAddClicked(); break;
                case IDC_TILE_EDIT: TileEditToggle(); break;
                case IDC_TILE_PREV: TileCycleFunc(g_tileSel, -1); break;
                case IDC_TILE_NEXT: TileCycleFunc(g_tileSel, +1); break;
                case IDC_TILE_REMOVE: TileRemoveClicked(); break;
                case IDC_CLOSE: HidePanelRestoreFg("close button"); break;
                case IDC_MODE_QUIET: ApplyMode(MODE_QUIET); break;
                case IDC_MODE_BALANCED: ApplyMode(MODE_BALANCED); break;
                case IDC_MODE_PERF: ApplyMode(MODE_PERF); break;
                case IDC_MODE_CUSTOM: ApplyMode(MODE_CUSTOM); break;
                case IDC_APPLY_LIMITS: ApplyLimits(); break;
                case IDC_APPLY_EPP: ApplyEpp(); break;
                case IDC_APPLY_THREADS: ApplyThreads(); break;
                case IDC_THREADS_RESET: {
                    int logical = LogicalProcessors();
                    if (g_hThreads) SendMessageW(g_hThreads, TBM_SETPOS, TRUE, logical);
                    UpdateThreadsLabel(); ApplyThreads(); break;
                }
                case IDC_FPS0: case IDC_FPS0 + 1: case IDC_FPS0 + 2:
                case IDC_FPS0 + 3: case IDC_FPS0 + 4: case IDC_FPS0 + 5:
                case IDC_FPS0 + 6: case IDC_FPS0 + 7:
                    ApplyFpsLimit(FPS_VALUES[id - IDC_FPS0]); break;
                case IDC_FAN_APPLY: ApplyFanCurve(); break;
                case IDC_FAN_COOLING: {
                    bool on = SendMessageW(g_hFanCooling, BM_GETCHECK, 0, 0) == BST_CHECKED;
                    ApplyFanCooling(on);
                    break;
                }
                case IDC_FAN_RESET:
                    SetFanSliders(g_fanInitial);
                    SetStatus(T(L"Кривая сброшена к исходной — нажми «Применить кривую»"));
                    break;
                case IDC_FAN_QUIET: {
                    static const int quiet[10] = {30,35,40,45,55,65,75,85,100,100};
                    FanPreset(quiet, T(L"Тихий"));
                    break;
                }
                case IDC_FAN_GAMING: {
                    // v2.2.4: Performance preset values from GoTweaks Lite (MIT)
                    static const int gaming[10] = {30,35,40,45,50,60,70,80,90,100};
                    FanPreset(gaming, T(L"Игровой"));
                    break;
                }
                case IDC_FAN_FACTORY: {
                    static const int factory[10] = {44,48,55,60,71,79,87,87,100,100};
                    FanPreset(factory, T(L"Заводская"));
                    break;
                }
                case IDC_FAN_MAX: {
                    static const int maxc[10] = {100,100,100,100,100,100,100,100,100,100};
                    FanPreset(maxc, T(L"Макс"));
                    break;
                }
                case IDC_RES0: case IDC_RES0 + 1: case IDC_RES0 + 2: case IDC_RES0 + 3:
                    ApplyResolution(id - IDC_RES0);
                    break;
                case IDC_HZ60: ApplyRefresh(60); break;
                case IDC_HZ144: ApplyRefresh(144); break;
                case IDC_MUTE: {
                    bool on = SendMessageW(g_hMute, BM_GETCHECK, 0, 0) == BST_CHECKED;
                    bool ok = WriteMute(on);
                    int vol = 0; bool mute = on;
                    if (ReadVolume(&vol, &mute))
                        SendMessageW(g_hMute, BM_SETCHECK, mute ? BST_CHECKED : BST_UNCHECKED, 0);
                    SetStatus(ok ? (mute ? T(L"Звук выключен (Mute)") : T(L"Звук включён"))
                                 : T(L"Ошибка Mute — см. лог"));
                    break;
                }
                case IDC_WARM_ENABLE: {
                    g_warmEnabled = SendMessageW(g_hWarmEnable, BM_GETCHECK,
                                                 0, 0) == BST_CHECKED;
                    bool ok = WarmApply("toggle");
                    WarmSaveIni();
                    if (!ok) {
                        g_warmEnabled = false;
                        WarmSyncUi();
                        WarmSaveIni();
                        SetStatus(T(L"Драйвер отклонил тёплый фильтр — см. лог"));
                    } else if (g_warmEnabled) {
                        wchar_t b[96];
                        swprintf(b, 96, T(L"Тёплый фильтр: %d%%"),
                                 g_warmIntensity);
                        SetStatus(b);
                    } else {
                        SetStatus(T(L"Тёплый фильтр выключен — цвет восстановлен"));
                    }
                    break;
                }
                case IDC_RSR_ENABLE: {
                    bool on = SendMessageW(g_hRsrEnable, BM_GETCHECK, 0, 0) == BST_CHECKED;
                    GfxSetEnabled(true, on);
                    break;
                }
                case IDC_RIS_ENABLE: {
                    bool on = SendMessageW(g_hRisEnable, BM_GETCHECK, 0, 0) == BST_CHECKED;
                    GfxSetEnabled(false, on);
                    break;
                }
                case IDC_WIFI: {
                    bool on = SendMessageW(g_hWifi, BM_GETCHECK, 0, 0) == BST_CHECKED;
                    SetStatus(on ? T(L"Включаю Wi-Fi…") : T(L"Выключаю Wi-Fi…"));
                    UpdateWindow(hwnd);
                    bool ok = WriteWifi(on);
                    Sleep(500);
                    bool actual = on;
                    bool readOk = ReadWifi(&actual);
                    if (readOk)
                        SendMessageW(g_hWifi, BM_SETCHECK, actual ? BST_CHECKED : BST_UNCHECKED, 0);
                    Log("wifi toggle want=%d ok=%d readOk=%d actual=%d",
                        on ? 1 : 0, ok ? 1 : 0, readOk ? 1 : 0, actual ? 1 : 0);
                    SetStatus(ok && readOk && actual == on
                        ? (on ? T(L"Wi-Fi включён") : T(L"Wi-Fi выключен"))
                        : T(L"Wi-Fi: не удалось переключить — см. лог"));
                    break;
                }
                case IDC_BT: {
                    bool on = SendMessageW(g_hBt, BM_GETCHECK, 0, 0) == BST_CHECKED;
                    SetStatus(on ? T(L"Включаю Bluetooth…") : T(L"Выключаю Bluetooth…"));
                    UpdateWindow(hwnd);
                    bool ok = WriteBluetooth(on);
                    Sleep(500);
                    // Checkbox state read is SetupAPI-only (fast, no
                    // WinRT). Note: SetupAPI sees the device node,
                    // which stays enabled when WinRT turns the radio
                    // off, so on a successful write we show the
                    // desired state and only log the SetupAPI read.
                    bool actual = on;
                    bool readOk = ReadBluetooth(&actual);
                    SendMessageW(g_hBt, BM_SETCHECK,
                                 (ok ? on : (readOk ? actual : !on))
                                     ? BST_CHECKED : BST_UNCHECKED, 0);
                    Log("bt toggle want=%d ok=%d setupApiReadOk=%d setupApiActual=%d",
                        on ? 1 : 0, ok ? 1 : 0, readOk ? 1 : 0, actual ? 1 : 0);
                    if (ok) g_btExplicitOffSession = !on;
                    if (ok && !on) {
                        // v1.7.1: verify the device node survived
                        // the radio-off; warn if it dropped out of
                        // PnP enumeration (reboot may hide it).
                        bool present = BtDevicePresent();
                        Log("bt toggle off: devicePresent=%d enumerated=%d",
                            present ? 1 : 0, BtRadioEnumerated() ? 1 : 0);
                        if (!present)
                            Log("bt toggle off WARNING: device not present after radio-off");
                    }
                    SetStatus(ok
                        ? (on ? T(L"Bluetooth включён")
                              : T(L"Bluetooth выключен. Если после перезагрузки он пропадёт, включи его в Диспетчере устройств (скрытые устройства)"))
                        : T(L"Windows не даёт переключить Bluetooth из программы"));
                    break;
                }
                case IDC_OV_ALERTS: {
                    bool on = SendMessageW(g_hOvAlerts, BM_GETCHECK, 0, 0) == BST_CHECKED;
                    OvSetAlerts(on);
                    break;
                }
                case IDC_OV_BATTIME: {
                    bool on = SendMessageW(g_hOvBatTime, BM_GETCHECK, 0, 0) == BST_CHECKED;
                    OvSetBatTime(on);
                    break;
                }
                case IDC_OV_BG: {
                    bool on = SendMessageW(g_hOvBg, BM_GETCHECK, 0, 0) == BST_CHECKED;
                    OvSetBgPlate(on);
                    break;
                }
                case IDC_OV_OUTLINE: {
                    bool on = SendMessageW(g_hOvOutline, BM_GETCHECK, 0, 0) == BST_CHECKED;
                    OvSetTextOutline(on);
                    break;
                }
                case IDC_OV_LAYOUT0: case IDC_OV_LAYOUT0 + 1:
                case IDC_OV_LAYOUT0 + 2:
                    OvSetLayout(id - IDC_OV_LAYOUT0); break;
                case IDC_OV_FSRC0: case IDC_OV_FSRC0 + 1:
                case IDC_OV_FSRC0 + 2:
                    OvSetFrameSource(id - IDC_OV_FSRC0); break;
                case IDC_OV_STYLE0: case IDC_OV_STYLE0 + 1:
                    OvSetStyle(id - IDC_OV_STYLE0); break;
                case IDC_OV_PALETTE0: case IDC_OV_PALETTE0 + 1:
                case IDC_OV_PALETTE0 + 2: case IDC_OV_PALETTE0 + 3:
                case IDC_OV_PALETTE0 + 4:
                    OvSetPalette(id - IDC_OV_PALETTE0); break;
                case IDC_START_SCREEN0: case IDC_START_SCREEN0 + 1: {
                    g_startScreen = id - IDC_START_SCREEN0;
                    AppearanceSaveIni();
                    AppearanceSyncLabels();
                    Log("start screen setting -> %s",
                        g_startScreen == 0 ? "tiles" : "sections");
                    SetStatus(T(g_startScreen == 0
                        ? L"Стартовый экран: плитки (при открытии панели)"
                        : L"Стартовый экран: разделы (как раньше)"));
                    break;
                }
                case IDC_HEADER_STYLE0: case IDC_HEADER_STYLE0 + 1: {
                    g_headerStyle = id - IDC_HEADER_STYLE0;
                    AppearanceSaveIni();
                    AppearanceSyncLabels();
                    Log("header style setting -> %s",
                        g_headerStyle == 0 ? "cards" : "plain");
                    ApplyHeaderStyle("setting");
                    SetStatus(T(g_headerStyle == 0
                        ? L"Шапка: плашки"
                        : L"Шапка: обычная (как раньше)"));
                    break;
                }
                case IDC_PALETTE: TogglePaletteWindow(); break;
                case IDC_PALETTE_RESET: PaletteResetDefault(); break;
                case IDC_PROF_ADD: ProfileAddClicked(); break;
                case IDC_PROF_REMOVE: ProfileRemoveClicked(); break;
                case IDC_APP_THEME0: case IDC_APP_THEME0 + 1:
                case IDC_APP_THEME0 + 2: case IDC_APP_THEME0 + 3:
                case IDC_APP_THEME0 + 4: case IDC_APP_THEME0 + 5:
                case IDC_APP_THEME0 + 6: case IDC_APP_THEME0 + 7:
                case IDC_APP_THEME0 + 8: case IDC_APP_THEME0 + 9: {
                    ApplyThemeLive(id - IDC_APP_THEME0);
                    const wchar_t* tn[10] = {L"Тёмная", L"Светлая",
                        L"Синяя", L"Фиолетовая", L"Зелёная", L"Красная",
                        L"Оранжевая", L"Розовая", L"Бирюзовая", L"Графит"};
                    wchar_t b[64];
                    swprintf(b, 64, T(L"Тема панели: %s"),
                             T(tn[id - IDC_APP_THEME0]));
                    SetStatus(b);
                    break;
                }
                case IDC_SAVE_SETTINGS: SaveSettings(); break;
                case IDC_AUTOSETUP: AutoSetupLunaControl(); break;
                case IDC_SELFCHECK: // v2.7.2
                    SelfCheckStart(true);
                    SelfCheckRefreshUi();
                    break;
                case IDC_RESTART_ADMIN: { // v2.7.6
                    if (IsUserAnAdmin()) {
                        SetStatus(T(L"Уже запущена от администратора"));
                        break;
                    }
                    Log("restart as admin requested (admin=0)");
                    HINSTANCE r = ShellExecuteW(nullptr, L"runas",
                        ExePath().c_str(),
                        L"--elevated --restart-admin", nullptr,
                        SW_SHOWNORMAL);
                    if ((INT_PTR)r > 32) {
                        Log("restart as admin: elevated copy launched, quitting unelevated");
                        SetStatus(T(L"Перезапускаю от администратора…"));
                        g_quitting = true;
                        DestroyWindow(hwnd);
                    } else {
                        Log("restart as admin declined/failed result=%lld err=%lu",
                            (long long)(INT_PTR)r, GetLastError());
                        SetStatus(T(L"Запрос прав администратора отклонён — программа продолжает работу без них, прошивка недоступна"));
                    }
                    break;
                }
                case IDC_EXPORT_SETTINGS: ExportSettings(); break;
                case IDC_IMPORT_SETTINGS: ImportSettings(); break;
                case IDC_UPDATE_CHECK: CheckUpdates(true); break;
                case IDC_STARTUP_VIB: {
                    g_startupVibration = SendMessageW(g_hStartupVib, BM_GETCHECK, 0, 0) == BST_CHECKED;
                    IniSetInt("gamepad", "startup_vibration", g_startupVibration ? 1 : 0);
                    Log("startup vibration -> %d", g_startupVibration ? 1 : 0);
                    SetStatus(g_startupVibration ? T(L"Вибрация при запуске панели включена") : T(L"Вибрация при запуске панели выключена"));
                    break;
                }
                case IDC_UPDATE_DOWNLOAD: StartUpdateDownload(); break;
                case IDC_UPDATE_WHATSNEW: ShowWhatsNew(false); break;
                case IDC_UPDATE_AUTO: {
                    bool on = SendMessageW(g_hUpdateAuto, BM_GETCHECK,
                                           0, 0) == BST_CHECKED;
                    std::wstring ini = ExeDir() + L"\\lunacontrol.ini";
                    WritePrivateProfileStringW(L"update",
                        L"check_on_startup", on ? L"1" : L"0", ini.c_str());
                    Log("update check_on_startup -> %d", on ? 1 : 0);
                    break;
                }
                case IDC_UPDATE_OPEN: {
                    // v2.8.0 point 9: was dead before an update
                    // check (empty url -> status only). Always open
                    // the releases page; GitHub project button below
                    // opens the repo root, so no duplication.
                    std::wstring url = g_updateUrl.empty()
                        ? std::wstring(L"https://github.com/XENRIC-405/LunaControl/releases/latest")
                        : g_updateUrl;
                    HINSTANCE r = ShellExecuteW(nullptr, L"open",
                        url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    Log("release page open url=%s result=%lld err=%lu",
                        ToUtf8(url.c_str()).c_str(),
                        (long long)(INT_PTR)r, GetLastError());
                    SetStatus(T(L"Открываю страницу релиза…"));
                    break;
                }
                case IDC_FEEDBACK_TG: { // v2.5.0 feedback links
                    HINSTANCE r = ShellExecuteW(nullptr, L"open",
                        L"https://t.me/simple_passerby", nullptr,
                        nullptr, SW_SHOWNORMAL);
                    Log("feedback telegram open result=%lld err=%lu",
                        (long long)(INT_PTR)r, GetLastError());
                    SetStatus(T(L"Открываю Telegram разработчика…"));
                    break;
                }
                case IDC_FEEDBACK_GH: {
                    HINSTANCE r = ShellExecuteW(nullptr, L"open",
                        L"https://github.com/XENRIC-405/LunaControl",
                        nullptr, nullptr, SW_SHOWNORMAL);
                    Log("feedback github open result=%lld err=%lu",
                        (long long)(INT_PTR)r, GetLastError());
                    SetStatus(T(L"Открываю GitHub проекта…"));
                    break;
                }
                case 7001: // tray: open panel
                    if (!IsWindowVisible(hwnd)) TogglePanel();
                    else ForcePanelForeground("tray open");
                    break;
                case 7002: OvToggleEmbedded("tray menu"); break;
                case 7003: g_quitting = true; DestroyWindow(hwnd); break;
                case IDC_LANG_RU: ApplyLanguage(0, true); break;
                case IDC_LANG_EN: ApplyLanguage(1, true); break;
                case IDC_CHARGE_LIMIT: {
                    bool on = SendMessageW(g_hChargeLimit, BM_GETCHECK,
                                           0, 0) == BST_CHECKED;
                    ApplyChargeLimit(on);
                    break;
                }
                case IDC_OV_PRESET0: case IDC_OV_PRESET0 + 1:
                case IDC_OV_PRESET0 + 2: case IDC_OV_PRESET0 + 3:
                    OvPreset(id - IDC_OV_PRESET0); break;
                case IDC_OV_BLOCK0: case IDC_OV_BLOCK0 + 1:
                case IDC_OV_BLOCK0 + 2: case IDC_OV_BLOCK0 + 3:
                case IDC_OV_BLOCK0 + 4: case IDC_OV_BLOCK0 + 5:
                case IDC_OV_BLOCK0 + 6: case IDC_OV_BLOCK0 + 7:
                case IDC_OV_BLOCK0 + 8: case IDC_OV_BLOCK0 + 9:
                case IDC_OV_BLOCK0 + 10: case IDC_OV_BLOCK0 + 11:
                case IDC_OV_BLOCK0 + 12: case IDC_OV_BLOCK0 + 13: {
                    int idx = id - IDC_OV_BLOCK0;
                    bool on = SendMessageW(g_hOvBlock[idx], BM_GETCHECK, 0, 0) == BST_CHECKED;
                    OvSetBlock(idx, on);
                    break;
                }
                case IDC_GP_VIB0: case IDC_GP_VIB0 + 1:
                case IDC_GP_VIB0 + 2: case IDC_GP_VIB0 + 3:
                    GpApplyVib(id - IDC_GP_VIB0); break;
                case IDC_GP_LIGHT: {
                    bool on = SendMessageW(g_hGpLight, BM_GETCHECK, 0, 0) == BST_CHECKED;
                    GpApplyLightOn(on);
                    break;
                }
                case IDC_GP_COLOR0: case IDC_GP_COLOR0 + 1:
                case IDC_GP_COLOR0 + 2: case IDC_GP_COLOR0 + 3:
                case IDC_GP_COLOR0 + 4: case IDC_GP_COLOR0 + 5: {
                    const int* col = GP_COLORS[id - IDC_GP_COLOR0];
                    g_gp.r = col[0]; g_gp.g = col[1]; g_gp.b = col[2];
                    if (!g_gp.light) { g_gp.light = true;
                        BYTE cmd[] = {0x06, 0x70, 0x02, 0x03, 0x01, 0x01};
                        GpBoth(cmd, 6, 3, "light-onoff");
                    }
                    GpApplyLightProfile();
                    break;
                }
                case IDC_GP_LMODE0: case IDC_GP_LMODE0 + 1:
                case IDC_GP_LMODE0 + 2: case IDC_GP_LMODE0 + 3:
                    g_gp.lmode = id - IDC_GP_LMODE0 + 1;
                    GpApplyLightProfile();
                    break;
                case IDC_GP_TOUCH: {
                    bool on = SendMessageW(g_hGpTouch, BM_GETCHECK, 0, 0) == BST_CHECKED;
                    GpApplyTouch(on);
                    break;
                }
                case IDC_GP_TPVIB0: case IDC_GP_TPVIB0 + 1:
                case IDC_GP_TPVIB0 + 2: case IDC_GP_TPVIB0 + 3:
                    GpApplyTpVib(id - IDC_GP_TPVIB0 + 1); break;
                case IDC_GP_SLEEP0: case IDC_GP_SLEEP0 + 1:
                case IDC_GP_SLEEP0 + 2: case IDC_GP_SLEEP0 + 3:
                case IDC_GP_SLEEP0 + 4: case IDC_GP_SLEEP0 + 5:
                    GpApplySleep(GP_SLEEP_VALUES[id - IDC_GP_SLEEP0]);
                    break;
                case IDC_GP_REMAP_PREV0: case IDC_GP_REMAP_PREV0 + 1:
                case IDC_GP_REMAP_PREV0 + 2: case IDC_GP_REMAP_PREV0 + 3:
                case IDC_GP_REMAP_PREV0 + 4:
                    GpCycleRemap(id - IDC_GP_REMAP_PREV0, -1); break;
                case IDC_GP_REMAP_NEXT0: case IDC_GP_REMAP_NEXT0 + 1:
                case IDC_GP_REMAP_NEXT0 + 2: case IDC_GP_REMAP_NEXT0 + 3:
                case IDC_GP_REMAP_NEXT0 + 4:
                    GpCycleRemap(id - IDC_GP_REMAP_NEXT0, +1); break;
                case IDC_GP_REMAP_RESET: {
                    static DWORD armTick = 0;
                    if (GetTickCount() - armTick > 5000) {
                        armTick = GetTickCount();
                        SetStatus(T(L"Нажми ещё раз, чтобы сбросить все кнопки"));
                        Log("remap reset armed");
                    } else {
                        armTick = 0;
                        bool ok = true;
                        for (int i = 0; i < 5; i++) {
                            if (GpWriteRemap(i, 0)) g_gp.remap[i] = 0;
                            else ok = false;
                            Sleep(50);
                        }
                        if (ok) RemapSaveIni();
                        RemapSyncLabels();
                        Log("remap reset all ok=%d", ok ? 1 : 0);
                        SetStatus(ok ? T(L"Все кнопки сброшены по умолчанию")
                                     : T(L"Сброс не удался — геймпад не найден"));
                    }
                    break;
                }
                case IDC_LEGION_PREV0: case IDC_LEGION_PREV0 + 1:
                    LegionCycle(id - IDC_LEGION_PREV0, -1); break;
                case IDC_LEGION_NEXT0: case IDC_LEGION_NEXT0 + 1:
                    LegionCycle(id - IDC_LEGION_NEXT0, +1); break;
                case IDC_LEGION_LONG_PREV0: case IDC_LEGION_LONG_PREV0 + 1:
                    LegionCycle(id - IDC_LEGION_LONG_PREV0, -1, true); break;
                case IDC_LEGION_LONG_NEXT0: case IDC_LEGION_LONG_NEXT0 + 1:
                    LegionCycle(id - IDC_LEGION_LONG_NEXT0, +1, true); break;

                case IDC_MACRO_PREV:
                    g_macroSel = (g_macroSel + MACRO_COUNT - 1) % MACRO_COUNT;
                    if (g_macroRecording) MacroRecordStop();
                    MacroSyncUi(); break;
                case IDC_MACRO_NEXT:
                    g_macroSel = (g_macroSel + 1) % MACRO_COUNT;
                    if (g_macroRecording) MacroRecordStop();
                    MacroSyncUi(); break;
                case IDC_MACRO_RECORD:
                    if (g_macroRecording) MacroRecordStop();
                    else MacroRecordStart();
                    break;
                case IDC_MACRO_CLEAR: {
                    MacroHoldReleaseAll(4, "macro clear");
                    if (g_macroRecording) MacroRecordStop();
                    g_macros[g_macroSel].clear();
                    MacroSaveIni();
                    wchar_t b[96];
                    swprintf(b, 96, T(L"Макрос %d очищен"), g_macroSel + 1);
                    SetStatus(b);
                    Log("macro %d cleared", g_macroSel + 1);
                    MacroSyncUi();
                    break;
                }
                case IDC_MACRO_MODE0: case IDC_MACRO_MODE0 + 1:
                case IDC_MACRO_MODE0 + 2: {
                    int mode = id - IDC_MACRO_MODE0;
                    MacroHoldReleaseAll(2, "mode change");
                    g_macroMode[g_macroSel] = mode;
                    g_macroRepeat[g_macroSel] = mode == 1;
                    MacroSaveIni();
                    Log("macro %d mode -> %d interval=%d",
                        g_macroSel + 1, mode,
                        g_macroRepeatMs[g_macroSel]);
                    wchar_t b[160];
                    if (mode == 1)
                        swprintf(b, 160,
                            T(L"Макрос %d: режим — повтор при удержании, интервал %d мс"),
                            g_macroSel + 1, g_macroRepeatMs[g_macroSel]);
                    else if (mode == 2)
                        swprintf(b, 160,
                            T(L"Макрос %d: режим — удержание клавиши (push-to-talk)"),
                            g_macroSel + 1);
                    else
                        swprintf(b, 160,
                            T(L"Макрос %d: режим — обычный"),
                            g_macroSel + 1);
                    SetStatus(b);
                    MacroSyncUi();
                    break;
                }
                case IDC_MACRO_TEST:
                    if (g_macros[g_macroSel].empty()) {
                        wchar_t b[128];
                        swprintf(b, 128,
                            T(L"Макрос %d пустой — сначала запиши его"),
                            g_macroSel + 1);
                        SetStatus(b);
                    } else MacroPlay(g_macroSel, "test button");
                    break;
                case IDC_MACRO_PRESET0: case IDC_MACRO_PRESET0 + 1:
                case IDC_MACRO_PRESET0 + 2: case IDC_MACRO_PRESET0 + 3:
                case IDC_MACRO_PRESET0 + 4:
                case IDC_MACRO_WIN_NEXT:
                case IDC_MACRO_WIN_PREV:
                    if (g_macroRecording) MacroRecordStop();
                    MacroPreset(id == IDC_MACRO_WIN_NEXT ? 5 : id == IDC_MACRO_WIN_PREV ? 6 : id - IDC_MACRO_PRESET0);
                    break;
                case IDC_SC_ENABLE: {
                    bool on = SendMessageW(g_hScEnable, BM_GETCHECK, 0, 0) == BST_CHECKED;
                    g_sc.enabled = on ? 1 : 0;
                    StickCursorSaveIni(); StickCursorSyncUi();
                    Log("stick cursor enabled=%d stick=%ld act=%ld mode=%ld",
                        on ? 1 : 0, g_sc.stick, g_sc.actBtn, g_sc.actMode);
                    SetStatus(on ? T(L"Стик-курсор включён")
                                 : T(L"Стик-курсор выключен"));
                    break;
                }
                case IDC_SC_STICK_PREV: case IDC_SC_STICK_NEXT:
                    g_sc.stick = g_sc.stick ? 0 : 1;
                    StickCursorSaveIni(); StickCursorSyncUi();
                    Log("stick cursor stick=%ld", g_sc.stick);
                    break;
                case IDC_SC_ACT_PREV: case IDC_SC_ACT_NEXT: {
                    int d = id == IDC_SC_ACT_NEXT ? 1 : -1;
                    g_sc.actBtn = (ClampLong(g_sc.actBtn, 0, 7) + d + 8) % 8;
                    StickCursorSaveIni(); StickCursorSyncUi();
                    Log("stick cursor actbtn=%ld", g_sc.actBtn);
                    if (g_sc.clicks != 0 && g_sc.actBtn == 6)
                        SetStatus(T(L"LT занята активацией: её клик отключён, второй триггер кликает как обычно"));
                    else if (g_sc.clicks != 0 && g_sc.actBtn == 7)
                        SetStatus(T(L"RT занята активацией: её клик отключён, второй триггер кликает как обычно"));
                    else {
                        wchar_t b[128];
                        swprintf(b, 128, T(L"Стик-курсор: кнопка %s, режим %s"),
                                 T(ACT_BTN_NAMES[(int)g_sc.actBtn]),
                                 T(ACT_MODE_NAMES[g_sc.actMode ? 1 : 0]));
                        SetStatus(b);
                    }
                    break;
                }
                case IDC_SC_MODE_PREV: case IDC_SC_MODE_NEXT:
                    g_sc.actMode = g_sc.actMode ? 0 : 1;
                    StickCursorSaveIni(); StickCursorSyncUi();
                    Log("stick cursor actmode=%ld", g_sc.actMode);
                    break;
                case IDC_SC_CLICKS_PREV: case IDC_SC_CLICKS_NEXT: {
                    int d = id == IDC_SC_CLICKS_NEXT ? 1 : -1;
                    g_sc.clicks = (ClampLong(g_sc.clicks, 0, 2) + d + 3) % 3;
                    StickCursorSaveIni(); StickCursorSyncUi();
                    Log("stick cursor clicks=%ld actbtn=%ld",
                        g_sc.clicks, g_sc.actBtn);
                    if (g_sc.clicks != 0 && g_sc.actBtn == 6)
                        SetStatus(T(L"LT занята активацией: её клик отключён, второй триггер кликает как обычно"));
                    else if (g_sc.clicks != 0 && g_sc.actBtn == 7)
                        SetStatus(T(L"RT занята активацией: её клик отключён, второй триггер кликает как обычно"));
                    else {
                        wchar_t b[128];
                        swprintf(b, 128, T(L"Стик-курсор: клики %s"),
                                 T(SC_CLICKS_NAMES[(int)g_sc.clicks]));
                        SetStatus(b);
                    }
                    break;
                }
                case IDC_GP_CAL0: case IDC_GP_CAL0 + 1:
                case IDC_GP_CAL0 + 2: case IDC_GP_CAL0 + 3:
                    CalButtonClicked(id - IDC_GP_CAL0); break;
                case IDC_GP_CAL_CANCEL:
                    CalCancel(); break;
                case IDC_SYS0: case IDC_SYS0 + 1: case IDC_SYS0 + 2:
                case IDC_SYS0 + 3: case IDC_SYS0 + 4: case IDC_SYS0 + 5:
                case IDC_SYS0 + 6: case IDC_SYS0 + 7: case IDC_SYS0 + 8:
                case IDC_SYS0 + 9: case IDC_SYS0 + 10:
                case IDC_SYS0 + 11: case IDC_SYS0 + 12:
                    SystemAction(id - IDC_SYS0); break;
                case IDC_SYS_MIC: {
                    bool on = SendMessageW(g_hSysMic, BM_GETCHECK, 0, 0) == BST_CHECKED;
                    bool actual = on;
                    bool ok = WriteMicMute(on, &actual);
                    SendMessageW(g_hSysMic, BM_SETCHECK,
                                 actual ? BST_CHECKED : BST_UNCHECKED, 0);
                    SetStatus(ok ? (actual ? T(L"Микрофон выключен") : T(L"Микрофон включён"))
                                 : T(L"Ошибка микрофона — см. лог"));
                    break;
                }
                case IDC_PROF_APPLY0: case IDC_PROF_APPLY0 + 1:
                case IDC_PROF_APPLY0 + 2: case IDC_PROF_APPLY0 + 3:
                case IDC_PROF_APPLY0 + 4: case IDC_PROF_APPLY0 + 5:
                case IDC_PROF_APPLY0 + 6: case IDC_PROF_APPLY0 + 7: {
                    int idx = id - IDC_PROF_APPLY0;
                    if (!g_profiles[idx].filled) {
                        wchar_t b[160];
                        swprintf(b, 160, T(L"%s пустой — сначала «Сохранить текущие»"),
                                 ProfileDisplayName(idx).c_str());
                        SetStatus(b);
                        Log("profile %d apply on empty slot", idx + 1);
                    } else {
                        std::wstring label = ProfileDisplayName(idx);
                        ApplyProfileData(g_profiles[idx], label.c_str());
                        AutoNoteManualApply(idx); // v1.9.3
                    }
                    break;
                }
                case IDC_PROF_SAVE0: case IDC_PROF_SAVE0 + 1:
                case IDC_PROF_SAVE0 + 2: case IDC_PROF_SAVE0 + 3:
                case IDC_PROF_SAVE0 + 4: case IDC_PROF_SAVE0 + 5:
                case IDC_PROF_SAVE0 + 6: case IDC_PROF_SAVE0 + 7: {
                    int idx = id - IDC_PROF_SAVE0;
                    SaveProfileSlot(idx);
                    RefreshProfilesSection();
                    RefreshAutoProfileUi();
                    wchar_t b[160];
                    swprintf(b, 160, T(L"%s сохранён (текущие настройки)"),
                             ProfileDisplayName(idx).c_str());
                    SetStatus(b);
                    break;
                }
                case IDC_PROF_DELETE0: case IDC_PROF_DELETE0 + 1:
                case IDC_PROF_DELETE0 + 2: case IDC_PROF_DELETE0 + 3:
                case IDC_PROF_DELETE0 + 4: case IDC_PROF_DELETE0 + 5:
                case IDC_PROF_DELETE0 + 6: case IDC_PROF_DELETE0 + 7: {
                    int idx = id - IDC_PROF_DELETE0;
                    static int armIdx = -1;
                    static DWORD armTick = 0;
                    if (!g_profiles[idx].filled) {
                        armIdx = -1;
                        wchar_t b[160];
                        swprintf(b, 160, T(L"%s уже пустой"),
                                 ProfileDisplayName(idx).c_str());
                        SetStatus(b);
                        Log("profile %d delete on empty slot", idx + 1);
                    } else if (armIdx != idx ||
                               GetTickCount() - armTick > 5000) {
                        armIdx = idx;
                        armTick = GetTickCount();
                        wchar_t b[160];
                        swprintf(b, 160,
                                 T(L"Нажми ещё раз, чтобы удалить %s"),
                                 ProfileDisplayName(idx).c_str());
                        SetStatus(b);
                        Log("profile %d delete armed", idx + 1);
                    } else {
                        armIdx = -1;
                        DeleteProfileSlot(idx);
                    }
                    break;
                }
                case IDC_AUTO_ENABLE: {
                    bool on = SendMessageW(g_hAutoEnable, BM_GETCHECK,
                                           0, 0) == BST_CHECKED;
                    AutoSetEnabled(on);
                    break;
                }
                case IDC_AUTO_PREV:
                    g_autoSel = (g_autoSel + g_profileVisible - 1) % g_profileVisible; // v2.8.0
                    RefreshAutoProfileUi();
                    SyncProfileNameEdit();
                    break;
                case IDC_AUTO_NEXT:
                    g_autoSel = (g_autoSel + 1) % g_profileVisible; // v2.8.0
                    RefreshAutoProfileUi();
                    SyncProfileNameEdit();
                    break;
                case IDC_PROF_RENAME:
                    RenameProfileSelected();
                    break;
                case IDC_PROF_NAME_EDIT:
                    if (HIWORD(wp) == EN_SETFOCUS && g_profNameTouchFocus) {
                        // Touch tap into the field: bring up the
                        // touch keyboard without hiding the panel.
                        g_profNameTouchFocus = false;
                        const wchar_t* tabtip =
                            L"C:\\Program Files\\Common Files\\microsoft shared\\ink\\TabTip.exe";
                        HINSTANCE r = ShellExecuteW(
                            nullptr, L"open", tabtip, nullptr, nullptr,
                            SW_SHOWNORMAL);
                        Log("profile rename TabTip result=%lld err=%lu",
                            (long long)(INT_PTR)r,
                            (INT_PTR)r > 32 ? 0 : GetLastError());
                    }
                    break;
                case IDC_AUTO_BIND:
                    AutoBindCurrentGame();
                    break;
                case IDC_AUTO_UNBIND:
                    AutoUnbindSelected();
                    break;
                case IDC_PROF_RESTORE:
                    if (g_snapshotTaken)
                        ApplyProfileData(g_startupSnapshot,
                                         T(L"Состояние при запуске"));
                    else
                        SetStatus(T(L"Снимок при запуске недоступен — см. лог"));
                    break;
                case IDC_PROF_BACKUP:
                    BackupSettings();
                    break;
                case IDC_RTSS_INSTALL: RtssInstallClicked(); break;
                case IDC_SESS_ENABLE: {
                    bool on = SendMessageW(g_hSessEnable, BM_GETCHECK, 0, 0) == BST_CHECKED;
                    SessSetEnabled(on);
                    break;
                }
                case IDC_SESS_PREV:
                    if (!g_sessList.empty()) {
                        g_sessSel = (g_sessSel + (int)g_sessList.size() - 1) % (int)g_sessList.size();
                        RefreshSessionsUi();
                    }
                    break;
                case IDC_SESS_NEXT:
                    if (!g_sessList.empty()) {
                        g_sessSel = (g_sessSel + 1) % (int)g_sessList.size();
                        RefreshSessionsUi();
                    }
                    break;
                case IDC_SESS_MARK: SessMarkCurrent(false); break;
                case IDC_SESS_EXCLUDE: SessMarkCurrent(true); break;
                case IDC_SESS_GAME_PREV:
                    if (!g_sessGames.empty()) {
                        g_sessGameSel = (g_sessGameSel + (int)g_sessGames.size() - 1) % (int)g_sessGames.size();
                        RefreshSessionsUi();
                    } break;
                case IDC_SESS_GAME_NEXT:
                    if (!g_sessGames.empty()) {
                        g_sessGameSel = (g_sessGameSel + 1) % (int)g_sessGames.size();
                        RefreshSessionsUi();
                    } break;
                case IDC_SESS_GAME_REMOVE: SessRemoveFromList(false); break;
                case IDC_SESS_EXCL_PREV:
                    if (!g_sessExcludes.empty()) {
                        g_sessExclSel = (g_sessExclSel + (int)g_sessExcludes.size() - 1) % (int)g_sessExcludes.size();
                        RefreshSessionsUi();
                    } break;
                case IDC_SESS_EXCL_NEXT:
                    if (!g_sessExcludes.empty()) {
                        g_sessExclSel = (g_sessExclSel + 1) % (int)g_sessExcludes.size();
                        RefreshSessionsUi();
                    } break;
                case IDC_SESS_EXCL_REMOVE: SessRemoveFromList(true); break;
                case IDC_SESS_FOLDER:
                    SessOpenFolder(); break;
                case IDC_SESS_DELETE:
                    SessDeleteAll(); break;
                case IDC_BOOST: {
                    bool on = SendMessageW(g_hBoost, BM_GETCHECK, 0, 0) == BST_CHECKED;
                    bool ok = WritePowerSetting(GUID_BOOST, on ? 1 : 0, "PERFBOOSTMODE");
                    DWORD back = 0xFFFFFFFF; ReadPowerSetting(GUID_BOOST, &back);
                    SetStatus(ok ? (on ? T(L"CPU Boost включён") : T(L"CPU Boost выключен"))
                                 : T(L"Ошибка записи CPU Boost"));
                    Log("boost toggle on=%d ok=%d readback=%lu", on ? 1 : 0, ok ? 1 : 0, back);
                    break;
                }
                case IDC_AUTOSTART: {
                    bool on = SendMessageW(g_hAutostart, BM_GETCHECK, 0, 0) == BST_CHECKED;
                    bool ok = SetAutostart(on);
                    SetStatus(ok ? (on ? T(L"Автозапуск включён") : T(L"Автозапуск выключен"))
                                 : T(L"Ошибка автозапуска"));
                    break;
                }
            }
            return 0;
        }
        case WM_HSCROLL: {
            Log("control hscroll id=%d code=%d val=%d",
                GetDlgCtrlID((HWND)lp), LOWORD(wp),
                (int)SendMessageW((HWND)lp, TBM_GETPOS, 0, 0));
            UpdateLimitLabels();
            UpdateEppLabel();
            UpdateThreadsLabel();
            UpdateFanLabels();
            HWND ctrl = (HWND)lp;
            if (ctrl == g_hBright) {
                UpdateBrightLabel();
                // Throttle WMI writes while dragging: apply 150 ms
                // after the last change.
                SetTimer(hwnd, 3, 150, nullptr);
            } else if (ctrl == g_hGpBright) {
                g_gp.bright = SliderVal(g_hGpBright);
                wchar_t b[16]; swprintf(b, 16, L"%d%%", g_gp.bright);
                SetWindowTextW(g_hGpBrightVal, b);
                SetTimer(hwnd, 5, 300, nullptr); // debounce profile write
            } else if (ctrl == g_hGpDzL) {
                wchar_t b[16]; swprintf(b, 16, L"%d%%", SliderVal(g_hGpDzL));
                SetWindowTextW(g_hGpDzLVal, b);
                SetTimer(hwnd, 7, 300, nullptr);
            } else if (ctrl == g_hGpDzR) {
                wchar_t b[16]; swprintf(b, 16, L"%d%%", SliderVal(g_hGpDzR));
                SetWindowTextW(g_hGpDzRVal, b);
                SetTimer(hwnd, 8, 300, nullptr);
            } else if (ctrl == g_hOvFont) {
                OvSetFontSize(SliderVal(g_hOvFont));
            } else if (ctrl == g_hOvBgTransp) {
                OvSetBgTransparency(SliderVal(g_hOvBgTransp));
            } else if (ctrl == g_hPanelTransp) {
                g_panelTransparency = SliderVal(g_hPanelTransp);
                if (g_hPanelTranspVal) {
                    wchar_t b[16];
                    swprintf(b, 16, L"%d%%", g_panelTransparency);
                    SetWindowTextW(g_hPanelTranspVal, b);
                    InvalidateRect(g_hPanelTranspVal, nullptr, TRUE);
                }
                ApplyPanelTransparency("slider"); // live, also mid-drag
                wchar_t b[64];
                swprintf(b, 64, T(L"Прозрачность панели: %d%%"),
                         g_panelTransparency);
                SetStatus(b);
                if (LOWORD(wp) != TB_THUMBTRACK) AppearanceSaveIni();
            } else if (ctrl == g_hAppWidth) {
                g_panelWidth = SliderVal(g_hAppWidth);
                AppearanceSyncLabels();
                if (LOWORD(wp) != TB_THUMBTRACK) {
                    AppearanceSaveIni();
                    ApplyPanelWidthLive();
                }
                wchar_t b[64];
                swprintf(b, 64, T(L"Ширина панели: %d"), g_panelWidth);
                SetStatus(b);
            } else if (ctrl == g_hWarmSlider) {
                g_warmIntensity = SliderVal(g_hWarmSlider);
                WarmSyncUi();
                if (g_warmEnabled) {
                    if (!WarmApply("slider"))
                        SetStatus(T(L"Драйвер отклонил тёплый фильтр — см. лог"));
                    else {
                        wchar_t b[96];
                        swprintf(b, 96, T(L"Тёплый фильтр: %d%%"),
                                 g_warmIntensity);
                        SetStatus(b);
                    }
                }
                if (LOWORD(wp) != TB_THUMBTRACK) WarmSaveIni();
            } else if (ctrl == g_hScSensX || ctrl == g_hScSensY ||
                       ctrl == g_hScDz || ctrl == g_hScActDelay) {
                g_sc.sensX = SliderVal(g_hScSensX);
                g_sc.sensY = SliderVal(g_hScSensY);
                g_sc.deadzone = SliderVal(g_hScDz);
                g_sc.actDelay = SliderVal(g_hScActDelay);
                StickCursorSyncUi();
                if (LOWORD(wp) != TB_THUMBTRACK) {
                    StickCursorSaveIni();
                    Log("stick cursor sens=%ld/%ld dz=%ld actdelay=%ld",
                        g_sc.sensX, g_sc.sensY, g_sc.deadzone,
                        g_sc.actDelay);
                }
            } else if (ctrl == g_hRsrSharp || ctrl == g_hRisSharp) {
                bool isRsr = ctrl == g_hRsrSharp;
                const GfxFeature& f = isRsr ? g_rsrState : g_risState;
                int snapped = GfxSnapSharpness(f, SliderVal(ctrl));
                HWND val = isRsr ? g_hRsrVal : g_hRisVal;
                if (val) {
                    wchar_t b[16]; swprintf(b, 16, L"%d", snapped);
                    SetWindowTextW(val, b);
                }
                if (LOWORD(wp) != TB_THUMBTRACK)
                    GfxSetSharpness(isRsr, snapped);
            } else if (ctrl == g_hMacroRepeatMs) {
                int ms = ((SliderVal(g_hMacroRepeatMs) + 25) / 50) * 50;
                if (ms < MACRO_REPEAT_MIN_MS) ms = MACRO_REPEAT_MIN_MS;
                if (ms > MACRO_REPEAT_MAX_MS) ms = MACRO_REPEAT_MAX_MS;
                g_macroRepeatMs[g_macroSel] = ms;
                if (g_hMacroRepeatVal) {
                    wchar_t b[24]; swprintf(b, 24, T(L"%d мс"), ms);
                    SetWindowTextW(g_hMacroRepeatVal, b);
                }
                if (LOWORD(wp) != TB_THUMBTRACK) {
                    SendMessageW(g_hMacroRepeatMs, TBM_SETPOS, TRUE, ms);
                    MacroSaveIni();
                    Log("macro %d repeat interval -> %d",
                        g_macroSel + 1, ms);
                    wchar_t b[128];
                    swprintf(b, 128,
                        T(L"Макрос %d: интервал повтора %d мс"),
                        g_macroSel + 1, ms);
                    SetStatus(b);
                }
            } else if (ctrl == g_hVol) {
                UpdateVolLabel();
                if (!WriteVolume(SliderVal(g_hVol)))
                    SetStatus(T(L"Ошибка громкости — см. лог"));
            }
            return 0;
        }
        case WM_VSCROLL: {
            int pos = g_scrollPos;
            switch (LOWORD(wp)) {
                case SB_LINEUP: pos -= 40; break;
                case SB_LINEDOWN: pos += 40; break;
                case SB_PAGEUP: pos -= g_viewH; break;
                case SB_PAGEDOWN: pos += g_viewH; break;
                case SB_THUMBTRACK:
                case SB_THUMBPOSITION: {
                    SCROLLINFO si{}; si.cbSize = sizeof(si); si.fMask = SIF_TRACKPOS;
                    GetScrollInfo(hwnd, SB_VERT, &si);
                    pos = si.nTrackPos;
                    break;
                }
                case SB_TOP: pos = 0; break;
                case SB_BOTTOM: pos = g_contentH; break;
            }
            // Same coalesced path as wheel/touch: thumb drag no longer
            // repaints synchronously on every SB_THUMBTRACK.
            if (LOWORD(wp) == SB_ENDSCROLL) FlushPendingScroll();
            else RequestScroll(pos);
            return 0;
        }
        case WM_MOUSEWHEEL: {
            int delta = GET_WHEEL_DELTA_WPARAM(wp);
            RequestScroll((g_pendingScroll >= 0 ? g_pendingScroll : g_scrollPos) - delta / 2);
            return 0;
        }
        case WM_SIZE: {
            int W = LOWORD(lp), H = HIWORD(lp);
            g_viewH = H - g_viewTop - g_bottomH;
            if (g_viewH < 100) g_viewH = 100;
            if (g_hContent)
                SetWindowPos(g_hContent, nullptr, 0, g_viewTop, W, g_viewH,
                             SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS);
            {
                double fs = PanelScaleF();
                if (g_hHint)
                    SetWindowPos(g_hHint, nullptr, 16,
                                 H - (int)(76 * fs + 0.5), W - 32,
                                 (int)(22 * fs + 0.5),
                                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS);
                if (g_hStatus)
                    SetWindowPos(g_hStatus, nullptr, 16,
                                 H - (int)(50 * fs + 0.5), W - 32,
                                 (int)(44 * fs + 0.5),
                                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS);
            }
            ApplyAppearanceLayout();
            ScrollTo(g_scrollPos);
            RedrawWindow(hwnd, nullptr, nullptr,
                         RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
            return 0;
        }
        case WM_DRAWITEM: {
            const DRAWITEMSTRUCT* di = (const DRAWITEMSTRUCT*)lp;
            if (IsHeaderCard(di->hwndItem)) DrawHeaderCard(di);
            else DrawButton(di);
            return TRUE;
        }
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN:
        case WM_CTLCOLOREDIT: {
            HDC dc = (HDC)wp;
            // v2.7.4 self-check signal reads red on any theme.
            if ((HWND)lp == g_hSelfWarn ||
                ((HWND)lp == g_hSelfCheckInfo &&
                 g_selfProblemCount > 0))
                SetTextColor(dc, RGB(230, 60, 60));
            else
                SetTextColor(dc, COL_TEXT);
            // Solid chip background. Hollow brush +
            // TRANSPARENT bk never erased old glyphs, so changing
            // value/status text overlapped into garbage, and the
            // trackbar thumb smeared. Solid theme bg repaints clean;
            // glass still shows between controls.
            SetBkMode(dc, OPAQUE);
            SetBkColor(dc, COL_BG);
            // Stock DC_BRUSH, never a deletable brush object:
            // controls cache the returned handle, and palette
            // changes delete the old g_brBg (black slider rects,
            // 2027-01-01). Color is set per paint, always current.
            SetDCBrushColor(dc, COL_BG);
            return (LRESULT)GetStockObject(DC_BRUSH);
        }
        case WM_ERASEBKGND: {
            RECT rc; GetClientRect(hwnd, &rc);
            FillRect((HDC)wp, &rc, PanelBgBrush());
            return 1;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            FillRect(dc, &ps.rcPaint, PanelBgBrush());
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_SHOWWINDOW: // v2.9.0: no preview buzz behind a hidden panel
            if (!wp) VibPreviewStop("panel hidden");
            SyncPanelPlate("showwindow", wp ? 1 : 0); // test: bg plate
            return DefWindowProcW(hwnd, msg, wp, lp);
        case WM_WINDOWPOSCHANGED: // test: keep bg plate glued
            SyncPanelPlate("poschanged");
            return DefWindowProcW(hwnd, msg, wp, lp);
        case WM_MOUSEACTIVATE:
            return DefWindowProcW(hwnd, msg, wp, lp);
        case WM_CLOSE:
            if (!g_quitting) { HidePanelRestoreFg("WM_CLOSE"); return 0; }
            MacroHoldReleaseAll(3, "quit");
            DestroyWindow(hwnd);
            return 0;
        case WM_ENDSESSION:
            return 0;
        case WM_DESTROY:
            MacroHoldReleaseAll(3, "quit");
            VibPreviewStop("quit"); // v2.9.0
            TrayRemove(); // v2.1.0
            WarmShutdown(); // v2.0.1: restore original gamma ramp
            CalShutdown(); // v1.9.8: stop calibration on quit
            if (g_macroRecording) MacroRecordStop();
            MacroHooksRemove();
            SessShutdown(); // v2.3.0 save live session
            OvShutdown();
            LegionListenerStop();
            UnregisterHotKey(hwnd, 1);
            UnregisterHotKey(hwnd, 2);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPSTR, int) {
    // Self-elevate (WMI writes and power settings need admin).
    bool elevated = false;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    // v2.6.9: update helper runs from LunaControl.exe.old,
    // before elevation and the single-instance mutex.
    if (argv && argc >= 2 &&
        wcscmp(argv[1], L"--update-helper") == 0) {
        int rc = RunUpdateHelper(argc, argv);
        LocalFree(argv);
        return rc;
    }
    bool restartAdmin = false; // v2.7.6 takeover from unelevated
    std::wstring extraArgs;
    for (int i = 1; argv && i < argc; i++) {
        if (wcscmp(argv[i], L"--elevated") == 0) elevated = true;
        if (wcscmp(argv[i], L"--restart-admin") == 0) restartAdmin = true;
        if (wcscmp(argv[i], L"--update-verify") == 0 && i + 1 < argc)
            g_updateVerifyToken = argv[i + 1];
        extraArgs += L"\""; extraArgs += argv[i]; extraArgs += L"\" ";
    }
    if (argv) LocalFree(argv);
    bool elevationDeclined = false; // v2.7.6 honest signal
    if (!IsUserAnAdmin() && !elevated) {
        std::wstring args = extraArgs + L"--elevated";
        HINSTANCE r = ShellExecuteW(nullptr, L"runas", ExePath().c_str(), args.c_str(),
                                    nullptr, SW_SHOWNORMAL);
        if ((INT_PTR)r > 32) return 0;
        // Elevation declined: continue unelevated. Firmware
        // and writes may fail; the self-check admin item,
        // header signal and Advanced description say so,
        // and the restart-as-admin button offers the way out.
        elevationDeclined = true;
    }

    // Single instance: second launch shows the existing panel.
    // v2.7.6: a restart-as-admin copy waits (up to ~10 s) for
    // the unelevated copy it replaces to release the mutex,
    // instead of just showing the old panel and exiting.
    HANDLE mutex = nullptr;
    for (int i = 0;; i++) {
        mutex = CreateMutexW(nullptr, FALSE, L"Local\\LunaControlMutex");
        if (!mutex || GetLastError() != ERROR_ALREADY_EXISTS) break;
        if (!restartAdmin || i >= 50) {
            HWND existing = FindWindowW(L"LunaControlPanel", nullptr);
            if (existing) PostMessageW(existing, WM_APP_SHOW, 0, 0);
            return 0;
        }
        CloseHandle(mutex); mutex = nullptr;
        Sleep(200);
    }

    // Log (append, beside exe).
    std::wstring logPath = ExeDir() + L"\\lunacontrol.log";
    g_log = _wfopen(logPath.c_str(), L"ab");
    Log("=== LunaControl v2.11.0 start (admin=%d) ===", IsUserAnAdmin() ? 1 : 0);
    RtssStaleOsdClear("startup"); // removed RTSS panel leftovers only
    if (restartAdmin)
        Log("restart as admin: took over from the unelevated copy");
    if (elevationDeclined)
        Log("elevation declined/unavailable: running unelevated admin=0, Lenovo firmware requires administrator");
    else if (!IsUserAnAdmin())
        Log("running unelevated admin=0, Lenovo firmware requires administrator");
    LogWindowsVersion(); // v2.6.8: which Windows, for sent logs
    InstallCrashGuard();

    // Settings from lunacontrol.ini beside exe.
    std::wstring iniPath = ExeDir() + L"\\lunacontrol.ini";
    g_panelWidth = (int)GetPrivateProfileIntW(L"panel", L"width", 440, iniPath.c_str());
    if (g_panelWidth < 360) g_panelWidth = 360;
    if (g_panelWidth > 640) g_panelWidth = 640;
    int startHidden = (int)GetPrivateProfileIntW(L"panel", L"start_hidden", 0, iniPath.c_str());
    {
        wchar_t lb[16] = {};
        GetPrivateProfileStringW(L"ui", L"lang", L"en", lb, 16, iniPath.c_str());
        g_lang = (wcscmp(lb, L"en") == 0) ? 1 : 0;
    }
    // v1.8: panel scale fixed at 105%, setting removed (old
    // [ui] scale key ignored). Collapsible section states:
    for (int i = 0; i < SECTION_COUNT; i++) {
        wchar_t kw[32], vb[16] = {};
        MultiByteToWideChar(CP_ACP, 0, SECTION_KEYS[i], -1, kw, 32);
        if (GetPrivateProfileStringW(L"sections", kw, L"", vb, 16,
                                     iniPath.c_str()) > 0) {
            g_sectionExpandedInit[i] = _wtoi(vb) != 0;
        } else if (strcmp(SECTION_KEYS[i], "tiles") == 0) {
            g_sectionExpandedInit[i] = false; // v2.8.0: collapsed by default
        } else if (strcmp(SECTION_KEYS[i], "tdp") == 0) { // v1.9 migration
            g_sectionExpandedInit[i] =
                GetPrivateProfileIntW(L"sections", L"mode", 1, iniPath.c_str()) != 0 ||
                GetPrivateProfileIntW(L"sections", L"limits", 0, iniPath.c_str()) != 0;
        } else if (strcmp(SECTION_KEYS[i], "quick") == 0) { // <- system
            g_sectionExpandedInit[i] =
                GetPrivateProfileIntW(L"sections", L"system", 0, iniPath.c_str()) != 0;
        } else {
            g_sectionExpandedInit[i] = false;
        }
    }
    // v2.8.0 one-time: tiles collapsed by default even if an
    // old ini saved them expanded; after this the user's own
    // expand/collapse choice is respected and saved as before.
    if (GetPrivateProfileIntW(L"sections", L"tiles_default_collapsed", 0, iniPath.c_str()) == 0) {
        g_sectionExpandedInit[0] = false;
        WritePrivateProfileStringW(L"sections", L"tiles", L"0", iniPath.c_str());
        WritePrivateProfileStringW(L"sections", L"tiles_default_collapsed", L"1", iniPath.c_str());
        Log("sections: tiles collapsed by default (one-time v2.8.0 migration)");
    }
    g_startupVibration = GetPrivateProfileIntW(L"gamepad", L"startup_vibration", 1, iniPath.c_str()) != 0;
    Log("ini: startup_vibration=%d", g_startupVibration ? 1 : 0);
    g_customColor = (COLORREF)GetPrivateProfileIntW(L"appearance", L"custom_color", (int)RGB(72,150,255), iniPath.c_str());
    {
        // v2.8.0 migration: old single-color palette derived
        // every element from custom_color; materialize that once
        // so per-element picks change only the chosen element.
        int bg = (int)GetPrivateProfileIntW(L"appearance", L"custom_bg", -1, iniPath.c_str());
        int btn = (int)GetPrivateProfileIntW(L"appearance", L"custom_btn", -1, iniPath.c_str());
        int txt = (int)GetPrivateProfileIntW(L"appearance", L"custom_text", -1, iniPath.c_str());
        if (bg >= 0 && btn >= 0 && txt >= 0) {
            g_customBg = (COLORREF)bg; g_customBtn = (COLORREF)btn;
            g_customText = (COLORREF)txt;
        } else if (GetPrivateProfileIntW(L"appearance", L"theme", 0, iniPath.c_str()) == 10) {
            g_customBg = MixCol(RGB(16,18,22), g_customColor, 0.14);
            g_customBtn = MixCol(g_customBg, g_customColor, 0.20);
            g_customText = RGB(240,242,246);
            Log("palette migration: legacy single color materialized per element");
        }
    }
    g_theme = (int)GetPrivateProfileIntW(L"appearance", L"theme", 0, iniPath.c_str());
    if (g_theme < 0 || g_theme > 10) g_theme = 0;
    // Test: start screen + panel transparency. Absent keys:
    // tiles first (new default being evaluated), opaque panel.
    g_startScreen = (int)GetPrivateProfileIntW(
        L"appearance", L"start_screen", 0, iniPath.c_str());
    if (g_startScreen < 0 || g_startScreen > 1) g_startScreen = 0;
    g_panelTransparency = (int)GetPrivateProfileIntW(
        L"appearance", L"panel_transparency", 0, iniPath.c_str());
    if (g_panelTransparency < 0) g_panelTransparency = 0;
    if (g_panelTransparency > 60) g_panelTransparency = 60;
    // Test: header cards default, plain lines as the choice.
    g_headerStyle = (int)GetPrivateProfileIntW(
        L"appearance", L"header_style", 0, iniPath.c_str());
    if (g_headerStyle < 0 || g_headerStyle > 1) g_headerStyle = 0;
    Log("ini: start_screen=%s panel_transparency=%d%% header_style=%s",
        g_startScreen == 0 ? "tiles" : "sections",
        g_panelTransparency,
        g_headerStyle == 0 ? "cards" : "plain");
    ApplyThemeColors(g_theme);
    Log("ini: width=%d start_hidden=%d theme=%d panel_scale=%d (fixed)",
        g_panelWidth, startHidden, g_theme, g_panelScale);

    // DPI awareness (best effort).
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    typedef BOOL (WINAPI* SetCtxFn)(HANDLE);
    if (user32) {
        auto fn = (SetCtxFn)GetProcAddress(user32, "SetProcessDpiAwarenessContext");
        if (fn) fn((HANDLE)-4); // PER_MONITOR_AWARE_V2
        else SetProcessDPIAware();
    }

    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_BAR_CLASSES};
    InitCommonControlsEx(&icc);

    {
        double fs = PanelScaleF();
        int body = PanelFontPx();
        g_font = CreateFontW(-body, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                             OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                             DEFAULT_PITCH, L"Segoe UI");
        g_fontBold = CreateFontW(-body, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                 DEFAULT_PITCH, L"Segoe UI");
        g_fontTitle = CreateFontW(-(int)(21 * fs + 0.5), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET,
                                  OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                  DEFAULT_PITCH, L"Segoe UI");
        g_fontSection = CreateFontW(-(int)(19 * fs + 0.5), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET,
                                    OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                    DEFAULT_PITCH, L"Segoe UI");
    }
    g_brBg = CreateSolidBrush(COL_BG);

    bool wmiOk = WmiInit();
    Log("WMI init ok=%d", wmiOk ? 1 : 0);

    WNDCLASSW wc{};
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(1)); // v2.1.3 embedded icon
    wc.hbrBackground = g_brBg;
    wc.lpszClassName = L"LunaControlPanel";
    RegisterClassW(&wc);
    WNDCLASSW cc{};
    cc.style = CS_HREDRAW | CS_VREDRAW;
    cc.lpfnWndProc = ContentProc;
    cc.hInstance = hInst;
    cc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    cc.hbrBackground = g_brBg;
    cc.lpszClassName = L"LunaControlContent";
    RegisterClassW(&cc);

    RECT work = PanelWorkArea(); // v2.6.0
    int W = EffectivePanelWidth();
    int H = work.bottom - work.top;
    int X = work.right - W;
    int Y = work.top;
    // v1.8.4: no WS_VSCROLL -- white scrollbar hidden at user
    // request; mouse wheel / touch swipe / gamepad scroll instead.
    g_hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_COMPOSITED, L"LunaControlPanel",
                             L"LunaControl", WS_POPUP | WS_BORDER | WS_CLIPCHILDREN,
                             X, Y, W, H, nullptr, nullptr, hInst, nullptr);
    if (!g_hwnd) { Log("CreateWindow failed err=%lu", GetLastError()); return 1; }
    SendMessageW(g_hwnd, WM_SETICON, ICON_SMALL,
        (LPARAM)LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR));
    SendMessageW(g_hwnd, WM_SETICON, ICON_BIG,
        (LPARAM)LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON, 32, 32, LR_DEFAULTCOLOR));
    ApplyPanelBackground();
    ApplyAppearanceLayout(); // g_hwnd valid only now

    if (!RegisterHotKey(g_hwnd, 1, MOD_CONTROL | MOD_ALT, 'C'))
        Log("RegisterHotKey Ctrl+Alt+C failed err=%lu", GetLastError());
    if (!RegisterHotKey(g_hwnd, 2, MOD_CONTROL | MOD_ALT, 'Q'))
        Log("RegisterHotKey Ctrl+Alt+Q failed err=%lu", GetLastError());

    {
        HWND fg = GetForegroundWindow();
        if (fg && fg != g_hwnd) g_lastFg = fg;
    }
    LegionListenerStart();
    LoadCurrentValues();
    OvInit(hInst);
    LoadProfiles();
    RefreshProfilesSection();
    LoadAutoProfile(); // v1.9.3
    RefreshAutoProfileUi();
    SessLoadConfig(); // v2.3.0
    RefreshSessionsUi();
    TilesLoadIni(); // v2.4.8
    TilesRefresh();
    ApplyAppearanceLayout();
    SyncProfileNameEdit(); // v1.9.4
    g_startupSnapshot = CaptureCurrentProfile("startup snapshot");
    g_snapshotTaken = true;
    Log("startup snapshot taken for restore");
    // v1.7.1: recover a Bluetooth radio that vanished after a
    // driver-level radio-off + reboot, before anything else.
    if (BtStartupRecovery())
        SetStatus(T(L"Bluetooth восстановлен при запуске"));
    // v2.4.6: autostart entry vs reality (stale path / Task
    // Manager disable), checkbox synced to the actual entry.
    {
        std::wstring asMsg = AutostartReconcile("startup");
        if (g_hAutostart)
            SendMessageW(g_hAutostart, BM_SETCHECK,
                         AutostartEnabled() ? BST_CHECKED : BST_UNCHECKED, 0);
        if (!asMsg.empty()) SetStatus(asMsg);
    }
    // v1.6: re-apply settings saved with «Сохранить настройки».
    RestoreSavedSettings();
    if (!wmiOk) SetStatus(T(L"Ошибка подключения к WMI Lenovo — см. lunacontrol.log"));

    TrayAdd(); // v2.1.0
    LoadSavedChangelog(); // v2.9.0 what's new after update
    RefreshUpdateButtons();
    if ((int)GetPrivateProfileIntW(L"update", L"check_on_startup", 0,
                                   iniPath.c_str()))
        CheckUpdates(false);
    WheelHookInstall(); // v2.4.9 wheel by cursor, not focus
    ApplyStartScreen("startup"); // test
    ShowWindow(g_hwnd, startHidden ? SW_HIDE : SW_SHOW);
    if (!startHidden) ForcePanelForeground("startup");
    UpdateWindow(g_hwnd);
    SelfCheckStart(false); // v2.7.2 background, panel not blocked
    // v2.6.9: tell the update helper this version really started.
    if (!g_updateVerifyToken.empty())
        MarkUpdateStarted(g_updateVerifyToken);
    WhatsNewMaybeShowAfterUpdate("startup"); // v2.9.0

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE &&
            WhatsNewWindowVisible()) {
            WhatsNewCloseWindow("Esc");
            continue;
        }
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE &&
            (msg.hwnd == g_hwnd || IsChild(g_hwnd, msg.hwnd))) {
            if (g_profNameEditing) { // v2.1.3 Esc exits editing only
                g_profNameEditing = false;
                Log("Esc exit profile name editing");
                continue;
            }
            HidePanelRestoreFg("Esc");
            continue;
        }
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN &&
            g_hProfNameEdit && msg.hwnd == g_hProfNameEdit) {
            g_profNameEditing = false;
            RenameProfileSelected();
            continue;
        }
        if (msg.message == WM_POINTERDOWN && g_hProfNameEdit &&
            msg.hwnd == g_hProfNameEdit) {
            UINT32 pid2 = GET_POINTERID_WPARAM(msg.wParam);
            POINTER_INPUT_TYPE pt2 = PT_POINTER;
            if (GetPointerType(pid2, &pt2) &&
                (pt2 == PT_TOUCH || pt2 == PT_PEN))
                g_profNameTouchFocus = true;
        }
        // Mouse wheel scrolls the panel (except over sliders, where it
        // adjusts the slider as usual).
        if (msg.message == WM_MOUSEWHEEL &&
            (msg.hwnd == g_hwnd || IsChild(g_hwnd, msg.hwnd))) {
            wchar_t cls[64] = {};
            GetClassNameW(msg.hwnd, cls, 64);
            if (wcscmp(cls, TRACKBAR_CLASSW) != 0) {
                RequestScroll((g_pendingScroll >= 0 ? g_pendingScroll : g_scrollPos)
                              - GET_WHEEL_DELTA_WPARAM(msg.wParam) / 2);
                continue;
            }
        }
        // v1.8.2: touch/pen drag scroll from ANY panel control
        // (except sliders). Section header strips cover the full
        // width, so swipes starting on them never reached the
        // canvas touch handler and the list would not scroll.
        // Tap still clicks: down/up dispatch normally unless the
        // finger moved past the drag threshold, then the press is
        // cancelled and the up is swallowed (no click).
        {
            static bool tTrack = false, tDrag = false;
            static int tStartY = 0, tStartScroll = 0;
            static HWND tTarget = nullptr;
            if ((msg.message == WM_POINTERDOWN ||
                 msg.message == WM_POINTERUPDATE ||
                 msg.message == WM_POINTERUP ||
                 msg.message == WM_POINTERCAPTURECHANGED) &&
                msg.hwnd != g_hwnd && msg.hwnd != g_hContent &&
                msg.hwnd != g_hCanvas && IsChild(g_hwnd, msg.hwnd)) {
                UINT32 pid = GET_POINTERID_WPARAM(msg.wParam);
                POINTER_INPUT_TYPE pt = PT_POINTER;
                wchar_t cls[64] = {};
                GetClassNameW(msg.hwnd, cls, 64);
                if (GetPointerType(pid, &pt) &&
                    (pt == PT_TOUCH || pt == PT_PEN) &&
                    wcscmp(cls, TRACKBAR_CLASSW) != 0) {
                    int py = GET_Y_LPARAM(msg.lParam);
                    if (msg.message == WM_POINTERDOWN) {
                        tTrack = true; tDrag = false;
                        tStartY = py; tStartScroll = g_scrollPos;
                        tTarget = msg.hwnd;
                    } else if (msg.message == WM_POINTERUPDATE && tTrack) {
                        if (!tDrag && abs(py - tStartY) > 8) {
                            tDrag = true;
                            if (tTarget && IsWindow(tTarget))
                                SendMessageW(tTarget, WM_CANCELMODE, 0, 0);
                            ReleaseCapture();
                        }
                        if (tDrag) {
                            RequestScroll(tStartScroll - (py - tStartY));
                            continue;
                        }
                    } else if ((msg.message == WM_POINTERUP ||
                                msg.message == WM_POINTERCAPTURECHANGED) &&
                               tTrack) {
                        bool wasDrag = tDrag;
                        tTrack = false; tDrag = false; tTarget = nullptr;
                        if (wasDrag) { FlushPendingScroll(); continue; }
                    }
                }
            }
            if (msg.message == WM_LBUTTONUP && tDrag) continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (g_wheelHook) { UnhookWindowsHookEx(g_wheelHook);
                       g_wheelHook = nullptr; }
    Log("=== LunaControl exit ===");
    if (g_log) fclose(g_log);
    if (mutex) CloseHandle(mutex);
    return 0;
}
