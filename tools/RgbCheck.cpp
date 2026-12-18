// Local, interactive Windows hardware check. Uses the same adapters as the app.
// Only --direct with explicit interaction may send the two fixed HID protocols.
#include "../src/lighting/AuraMouse.hpp"
#include "../src/lighting/DirectRgb.hpp"
#include "../src/lighting/AorusWmi.hpp"
#include "../src/lighting/WindowsLighting.hpp"
#include "../src/mouse/MouseDiagnostics.hpp"
#include "../src/mouse/HidInventory.hpp"
#include <atomic>
#include <shellapi.h>
#include <iomanip>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

namespace {
using namespace Lighting;
using namespace std::chrono;
using std::wstring;
using std::to_wstring;
std::atomic_bool cancelled{false};
BOOL WINAPI interrupt(DWORD event) {
    if (event!=CTRL_C_EVENT && event!=CTRL_BREAK_EVENT) return FALSE;
    cancelled.store(true);
    return TRUE;
}
bool active() { return !cancelled.load(); }
std::string utf8(const wstring& s) {
    int len=WideCharToMultiByte(CP_UTF8,0,s.data(),int(s.size()),nullptr,0,nullptr,nullptr);
    std::string result(len,'\0');
    if (len>0) WideCharToMultiByte(CP_UTF8,0,s.data(),int(s.size()),result.data(),len,nullptr,nullptr);
    return result;
}
void print(const wstring& line) {
    auto message=line+L"\r\n";
    DWORD count=0;
    WriteConsoleW(GetStdHandle(STD_OUTPUT_HANDLE),message.data(),DWORD(message.size()),&count,nullptr);
}
struct Report {
    std::ofstream file;
    void line(const wstring& message) {
        print(message);
        file<<utf8(message)<<'\n'<<std::flush;
    }
    void fault(const Fault& f) {
        if (!*f.stage) return;
        std::wostringstream text;
        text<<L"  "<<f.stage<<L" · HRESULT 0x"<<std::hex<<std::uppercase<<DWORD(f.code);
        line(text.str());
    }
    bool delivery(const wchar_t* adapter,const Delivery& d,steady_clock::time_point start) {
        auto ms=duration_cast<milliseconds>(steady_clock::now()-start).count();
        line(wstring(adapter)+L" · вызовы "+to_wstring(d.submitted)+L" · без ошибки API "+to_wstring(d.accepted)+
             L" · без повторной отправки "+to_wstring(d.cached)+L" · "+to_wstring(ms)+L" мс");
        if (!d.ok()) line(d.outcome==Reply::Rejected?L"Отказ контроллера":
                           d.outcome==Reply::Unknown?L"Ответ не подтверждён":
                           d.outcome==Reply::Cancelled?L"Проверка остановлена":L"Команда не отправлена");
        return d.ok();
    }
};
int ask(const wchar_t* help,int maximum,unsigned secondsLimit=30) {
    HANDLE input=GetStdHandle(STD_INPUT_HANDLE);
    if (!active()) return -1;
    // Discard any queued keypresses from the preceding decision.
    FlushConsoleInputBuffer(input);
    print(help);
    const auto end=steady_clock::now()+seconds(secondsLimit);
    while (active()&&steady_clock::now()<end) {
        if (WaitForSingleObject(input,100)!=WAIT_OBJECT_0) continue;
        INPUT_RECORD event{};
        DWORD n=0;
        if (!ReadConsoleInputW(input,&event,1,&n)) return -1;
        if (!n || event.EventType!=KEY_EVENT || !event.Event.KeyEvent.bKeyDown) continue;
        const auto key=event.Event.KeyEvent.uChar.UnicodeChar;
        if (key==27) return -1;
        if (key>=L'0'&&key<=L'0'+maximum) return int(key-L'0');
    }
    print(L"Время ожидания истекло. Новые команды не отправляются.");
    return -1;
}
bool saveMap(const Channels& map) {
    if (!permutation(map)) return false;
    auto dir=rgbDirectory();
    if (dir.empty()) return false;
    auto file=dir/L"gladius-1845.ini";
    auto temp=dir/L"gladius-1845.ini.tmp";
    {
        std::ofstream stream(temp,std::ios::binary|std::ios::trunc);
        if (!stream) return false;
        stream<<"[RGB]\r\nconfirmed=1\r\n";
        for (unsigned i=0;i<3;++i) stream<<"mouse"<<i+1<<"="<<map[i]<<"\r\n";
        stream.close();
        if (!stream) return false;
    }
    if (!MoveFileExW(temp.c_str(),file.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temp.c_str());
        return false;
    }
    return mouseMap()==map;
}
struct MouseTest {
    AuraMouse aura;
    Report& report;
    explicit MouseTest(Report& r):report(r){}
    ~MouseTest(){aura.close();}
    bool open() {
        if (!aura.open()) {
            report.line(L"Aura не получила управление.");
            report.fault(aura.fault());
            report.fault(aura.releaseFault());
            return false;
        }
        report.line(aura.numbered()?L"Aura · Mouse_1, Mouse_2, Mouse_3 · SwitchMode выполнен":
                                   L"Aura · мышь с тремя каналами · SwitchMode выполнен");
        return true;
    }
    void release() {
        if (!aura.ready()) return;
        aura.close();
        if (*aura.releaseFault().stage) report.fault(aura.releaseFault());
        else report.line(L"Aura · ReleaseControl(0) выполнен.");
    }
    bool apply(uint32_t common,const Colors& colors,bool logical) {
        auto start=steady_clock::now();
        auto d=aura.send(common,colors,logical);
        if (report.delivery(L"Aura",d,start)) return true;
        report.fault(aura.fault());
        return false;
    }
    bool test() {
        if (!open()) return false;
        const bool numbered=aura.numbered();
        if (!numbered&&!aura.mappedZones()) {
            report.line(L"Назначение каналов неизвестно. Проверка отдельных зон пропущена.");
            release();
            return false;
        }
        Channels answer=unmapped;
        constexpr const wchar_t* labels[]{L"логотип",L"колесо",L"основание"};
        for (unsigned i=0;i<3&&active();++i) {
            report.line(numbered?L"Проверяем Mouse_"+to_wstring(i+1):wstring(L"Проверяем ")+labels[i]);
            if (!apply(0,isolate(i),true)) break;
            auto key=ask(L"Что стало красным?   1 — логотип   2 — колесо   3 — основание   0 — не совпало или нет света",3);
            if (key<1) {
                report.line(key==0?L"Пользователь не подтвердил отдельное свечение.":L"Нет ответа.");
                break;
            }
            answer[i]=unsigned(key-1);
            report.line(wstring(L"Пользователь видит красный цвет · ")+labels[answer[i]]);
            if (!numbered && answer[i]!=i) { report.line(L"Физический порядок отличается от имён SDK."); break; }
        }
        release();
        if (!permutation(answer)||(!numbered&&answer!=Channels{0,1,2})) {
            report.line(L"Три независимые зоны не подтверждены. Карта не изменена.");
            return false;
        }
        report.line(L"Пользователь подтвердил все три зоны.");
        if (numbered&&ask(L"Сохранить привязку для этой мыши в Taskbar Fix?   1 — да   0 — нет",1)==1) {
            if (!saveMap(answer)) { report.line(L"Не удалось сохранить карту зон."); return false; }
            report.line(L"Карта сохранена и прочитана обратно.");
        }
        return true;
    }
};

// The Windows backend is used only for one matching kind/ID pair on BKF.
// Capability queries never send a color. A verified WMI profile takes priority.
class LaptopTest {
    AorusWmi wmi_;
    Report& report_;
#ifdef TF_LAMP_ARRAY
    Lamps::List lamps_;
    Lamps::Device* lamp(bool bar) {
        for (auto& d:lamps_.devices) if (d.group==(bar?2u:0u)) return &d;
        return nullptr;
    }
#endif
public:
    explicit LaptopTest(Report& r):report_(r){}
    bool denied() const { return wmi_.accessDenied(); }
    void inspect(bool runtime) {
        if (!aorusDetected()) { report_.line(L"AORUS 16 BKF не распознан."); return; }
        report_.line(L"AORUS 16 BKF обнаружен. Проверка контроллера без записи.");
        wmi_.open();
        if (wmi_.accessDenied()) report_.line(L"Windows запретила чтение экземпляра WMI.");
        if (wmi_.direct()) report_.line(L"Прямое чтение DCK_0 выполнено.");
        report_.fault(wmi_.enumerationFault());
        for (bool bar:{false,true}) {
            bool found=bar?wmi_.barFound():wmi_.keyboardFound();
            report_.line(wstring(bar?L"SetLightBar":L"SetRGBLed")+
                (!wmi_.signature(bar)?L" · сигнатура не подтверждена":
                 !found?L" · сигнатура найдена, экземпляр недоступен":
                 verified(bar)?L" · сигнатура и профиль найдены":
                 L" · нет профиля под этот BIOS. Запись WMI заблокирована."));
            if (!found) report_.fault(wmi_.fault(bar));
        }
#ifdef TF_LAMP_ARRAY
        if (!runtime) { report_.line(L"Windows Runtime недоступен."); return; }
        unsigned mask=(verified(false)?0u:keyboard)|(verified(true)?0u:ambient);
        lamps_.scan(mask,true,false,active);
        if (lamps_.failed) report_.line(L"Не удалось перечислить LampArray.");
        for (bool bar:{false,true}) if (!verified(bar)) {
            auto d=lamp(bar);
            wstring label=bar?L"LampArray · полоса":L"LampArray · клавиатура";
            if (!d) report_.line(label+(lamps_.ambiguous[bar?2:0]?L" · несколько совпадений":L" · нет совпадения"));
            else {
                try {
                    const auto lampCount=d->lamp.LampCount();
                    const auto vid=d->lamp.HardwareVendorId();
                    const auto pid=d->lamp.HardwareProductId();
                    std::wostringstream details;
                    details<<label<<L" · VID "<<std::hex<<unsigned(vid)<<L" PID "<<unsigned(pid)
                           <<L" · светодиодов "<<std::dec<<lampCount
                           <<(Lamps::available(d->lamp)?L" · доступно":L" · управление занято")
                           <<(bar?L"":d->indices.empty()?L" · только общий цвет":L" · три области");
                    report_.line(details.str());
                } catch (...) { report_.line(label+L" · свойства недоступны"); }
            }
        }
#else
        (void)runtime;
        report_.line(L"Сборка без заголовков Windows LampArray.");
#endif
    }
    bool verified(bool bar) const { return bar?wmi_.bar():wmi_.keyboard(); }
    bool usable(bool bar,bool zones) {
        if (verified(bar)) return true;
#ifdef TF_LAMP_ARRAY
        if (auto d=lamp(bar)) {
            try { return (!zones||bar||!d->indices.empty())&&Lamps::available(d->lamp); }
            catch (...) { return false; }
        }
#else
        (void)zones;
#endif
        return false;
    }
    struct NoOp { void operator()() const noexcept {} };
    template<class InFlight=NoOp>
    bool apply(bool bar,const OutputColors& frame,InFlight issued={}) {
        if (!active()) return false;
        const auto start=steady_clock::now();
        if (verified(bar)) {
            auto d=bar?wmi_.sendBar(frame.bar,active,issued):wmi_.sendKeyboard(frame.keyboard,active,issued);
            bool ok=report_.delivery(bar?L"WMI · полоса":L"WMI · клавиатура",d,start);
            if (!ok) report_.fault(wmi_.fault(bar));
            return ok;
        }
#ifdef TF_LAMP_ARRAY
        if (auto d=lamp(bar)) {
            auto result=Lamps::send(*d,frame);
            return report_.delivery(L"LampArray",result,start);
        }
#endif
        report_.line(L"Управление недоступно. Команда не отправлена.");
        return false;
    }
    bool test(bool bar) {
        const wchar_t* names[]{L"левая часть",L"центр",L"правая часть"};
        for (unsigned i=0;i<(bar?1u:3u);++i) {
            report_.line(wstring(L"Красный цвет · ")+(bar?L"задняя полоса":names[i]));
            auto frame=outputColors(fixedMode,testRed,{},{},{},{},100);
            frame.keyboard=isolate(i);
            if (!apply(bar,frame)) return false;
            const int key=ask(L"Красным светится только указанная зона проверяемого устройства?   1 — да   0 — нет",1);
            report_.line(key==1?L"Пользователь подтвердил свечение.":key==0?L"Свечение не совпало.":L"Нет ответа.");
            if (key!=1) return false;
            if (verified(bar)) std::this_thread::sleep_for(milliseconds(500));
        }
        return true;
    }
};
bool isElevated() {
    HANDLE token{};
    if (!OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&token)) return false;
    TOKEN_ELEVATION elevation{};
    DWORD count=0;
    bool ok=GetTokenInformation(token,TokenElevation,&elevation,sizeof(elevation),&count)!=FALSE;
    CloseHandle(token);
    return ok&&elevation.TokenIsElevated;
}
// The optional elevated process has no access to the normal test path,
// no file output, no profile loading, no device writes and no input data.
int readOnlyProbe() {
    Lamps::Apartment com;
    if (!com.ready() || !isElevated()) return 20;
    AorusWmi adapter;
    adapter.open(true);
    if (adapter.accessDenied()) return 21;
    if (!adapter.keyboardFound()&&!adapter.barFound()) return 22;
    return 40+(adapter.keyboardFound()?1:0)+(adapter.barFound()?2:0);
}
void compareAccess(Report& report) {
    if (isElevated()) { report.line(L"Отказ WMI при повышенных правах."); return; }
    print(L"Отказ WMI. Windows может запросить разрешение на отдельное чтение с правами администратора.");
    print(L"Можно отклонить запрос. Проверка мыши продолжится без повышения прав.");
    wchar_t exe[32768]{};
    auto n=GetModuleFileNameW(nullptr,exe,32768);
    if (!n||n>=32768) {report.line(L"Не удалось определить путь утилиты.");return;}
    SHELLEXECUTEINFOW sh{};
    sh.cbSize=sizeof(sh);
    sh.fMask=SEE_MASK_NOCLOSEPROCESS|SEE_MASK_NOASYNC;
    sh.lpVerb=L"runas";
    sh.lpFile=exe;
    sh.lpParameters=L"--wmi-read-only";
    sh.nShow=SW_HIDE;
    if (!ShellExecuteExW(&sh)||!sh.hProcess) {
        report.line(L"Повторное чтение WMI пропущено. Код Windows "+to_wstring(GetLastError()));
        return;
    }
    DWORD code=0;
    const bool done=WaitForSingleObject(sh.hProcess,15000)==WAIT_OBJECT_0 && GetExitCodeProcess(sh.hProcess,&code);
    CloseHandle(sh.hProcess);
    if (!done) report.line(L"Дополнительная проверка WMI не ответила за 15 секунд.");
    else if (code>=41&&code<=43) {
        report.line(L"С повышенными правами WMI доступен. Профиль и запись не проверялись.");
        report.line(wstring(L"Сигнатуры при повышении · SetRGBLed ")+((code&1)?L"да":L"нет")+
                    L" · SetLightBar "+((code&2)?L"да":L"нет"));
    } else if (code==21) report.line(L"Доступ запрещён и при повышении прав.");
    else report.line(L"Дополнительная проверка WMI без результата. Код "+to_wstring(code));
}
bool waitProbe(int ms) {
    const auto end=steady_clock::now()+milliseconds(ms);
    while (active()&&steady_clock::now()<end) {
        if (GetAsyncKeyState(VK_ESCAPE)&0x8000) {cancelled.store(true); return false;}
        std::this_thread::sleep_for(milliseconds(25));
    }
    return active();
}
bool runSeries(MouseTest& test,bool components) {
    auto& r=test.report;
    test.aura.selectComponents(components);
    r.line(components?L"Серия 2 · Red, Green, Blue":L"Серия 1 · Color");
    constexpr const wchar_t* names[]{L"Красный",L"Зелёный",L"Синий"};
    for (unsigned i=0;i<3;++i) {
        const auto color=probeColors[i];
        const Colors target{color,color,color};
        print(names[i]);
        for (unsigned repeat=0;repeat<3;++repeat) {
            if (!active()) return false;
            auto d=test.aura.send(color,target,false,true);
            if (!d.ok()) {r.fault(test.aura.fault());return false;}
            if (!waitProbe(500)) return false;
        }
        Colors actual{};
        bool read=test.aura.readSdk(actual);
        std::wostringstream line;
        line<<names[i]<<L" · Apply ×3 без ошибки · ";
        if (!read) line<<L"чтение SDK недоступно";
        else {
            line<<(actual==target?L"буфер SDK совпал":L"буфер SDK отличается")<<std::hex;
            for (auto c:actual) line<<L" #"<<std::setw(6)<<std::setfill(L'0')<<c;
        }
        r.line(line.str());
        if (!waitProbe(500)) return false;
    }
    return true;
}
bool saveRoute(Report& report,int route) {
    if (ask(L"Сохранить этот способ управления в Taskbar Fix?   1 — да   0 — пропустить",1)!=1) {
        report.line(L"Способ управления не изменён.");
        return true;
    }
    const auto dir=rgbDirectory();
    if (dir.empty()) return false;
    const auto file=dir/L"gladius-output.ini";
    if (!WritePrivateProfileStringW(L"RGB",L"route",to_wstring(route).c_str(),file.c_str()) ||
        readByte(file,L"route")!=route) {
        report.line(L"Ошибка сохранения способа вывода.");return false;
    }
    report.line(route==2?L"Сохранено управление Windows.":route==1?L"Сохранён вывод по каналам.":L"Сохранён вывод Color.");
    return true;
}
bool tryWindowsMouse(Report& report,bool runtime) {
#ifdef TF_LAMP_ARRAY
    if (active()&&runtime&&gladiusDetected()) {
        Lamps::List list;
        list.scan(mouse,false,true,active);
        if (!active()) return false;
        if (list.failed || list.ambiguous[1] || list.devices.size()!=1) {
            report.line(list.failed?L"Ошибка поиска LampArray.":list.ambiguous[1]?
                L"Несколько мышей LampArray. Отправка отменена.":L"Gladius II не обнаружена в LampArray.");
            return false;
        }
        auto& d=list.devices.front();
        try {
            if (d.group!=1 || !Lamps::available(d.lamp)) {
                report.line(L"Gladius II в LampArray занята или отключена.");return false;
            }
        } catch (...) {report.line(L"Ошибка состояния LampArray.");return false;}
        report.line(L"Gladius II доступна через Windows. Дополнительная серия без Aura.");
        for (auto c:probeColors) {
            if (!active()) return false;
            auto frame=outputColors(fixedMode,c,{},{},{},{},100);
            auto t=steady_clock::now();
            if (!report.delivery(L"LampArray · мышь",Lamps::send(d,frame),t)||!waitProbe(2000)) return false;
        }
        int seen=ask(L"Через Windows мышь показала красный, зелёный, затем синий?  1 — да   0 — нет",1,90);
        report.line(seen==1?L"Пользователь подтвердил серию Windows.":L"Серия Windows не подтверждена.");
        return seen==1 && saveRoute(report,2);
    }
#else
    (void)runtime;
#endif
    report.line(L"Проверка Windows LampArray недоступна.");
    return false;
}
bool quickMouse(Report& report,bool runtime) {
    print(L"Посмотрите на мышь. Две серии по 6 секунд, все зоны одновременно.");
    print(L"Ожидаются красный, зелёный, затем синий. Если Aura не поможет, проверим Windows. Esc — остановка.");
    print(L"Aura может вернуть все устройства ASUS к стандартному эффекту.");
    if (ask(L"1 — проверить мышь через Aura и при необходимости Windows    0 — выход",1,90)!=1) {
        report.line(L"Проверка мыши отменена.");return false;
    }
    MouseTest test(report);
    if (!test.open()) return !*test.aura.releaseFault().stage && tryWindowsMouse(report,runtime);
    bool first=waitProbe(750)&&runSeries(test,false);
    bool second=active()&&waitProbe(750)&&runSeries(test,true);
    test.release();
    if (!active() || *test.aura.releaseFault().stage) {report.line(L"Проверка остановлена.");return false;}
    if (!first&&!second) return tryWindowsMouse(report,runtime);
    int result=ask(L"В какой серии мышь показала все три цвета?  0 — ни в одной   1 — первой   2 — второй   3 — обеих",3,90);
    if (result<0) {report.line(L"Наблюдение не указано.");return false;}
    if (!result) {
        report.line(L"Пользователь не увидел полной смены цветов через Aura.");
        return tryWindowsMouse(report,runtime);
    }
    if (((result&1)&&!first)||((result&2)&&!second)) {
        report.line(L"Ответ не соответствует завершённым сериям. Изменений нет.");return false;
    }
    report.line(L"Ответ пользователя о видимых сериях · "+to_wstring(result));
    return saveRoute(report,result==2?1:0);
}

bool storeDirect(unsigned mask,Report& report) {
    auto root=rgbDirectory();
    if (root.empty() || mask>3) return false;
    auto file=root/L"direct-rgb.ini";
    if (!WritePrivateProfileStringW(L"RGB",L"confirmed",to_wstring(mask).c_str(),file.c_str())||
        readByte(file,L"confirmed")!=int(mask)) {
        report.line(L"Ошибка сохранения параметра HID.");
        return false;
    }
    report.line(L"Сохранено в настройках Taskbar Fix · HID "+to_wstring(mask));
    return true;
}
// The owner identified 7A5B as the rear strip. The static feature
// sequence is verified on 7A5A only; test the second node in isolation.
// No direct-mode guesses, Output commands or save flag are allowed here.
bool storeBar(bool confirmed,Report& report) {
    auto root=rgbDirectory();
    if(root.empty()) return false;
    auto file=root/L"direct-rgb.ini";
    if(!WritePrivateProfileStringW(L"RGB",L"bar-confirmed",confirmed?L"1":L"0",file.c_str())||
       readByte(file,L"bar-confirmed")!=(confirmed?1:0)) {
        report.line(L"Ошибка сохранения параметра полосы.");
        return false;
    }
    report.line(confirmed?L"Прямое управление полосой подтверждено":L"Прямое управление полосой выключено");
    return true;
}
void describeHid(Report& report,const Direct::Device& device,const wchar_t* name) {
    const auto& caps=device.caps();
    std::wostringstream detail;
    detail<<name<<L" · UsagePage "<<std::hex<<caps.UsagePage<<L" · Usage "<<caps.Usage
          <<L" · REV "<<device.version()<<std::dec<<L" · Input "<<caps.InputReportByteLength<<L" · Feature "<<caps.FeatureReportByteLength
          <<L" · Output "<<caps.OutputReportByteLength;
    report.line(detail.str());
}
int barTest(Report& report) {
    Direct::Device bar(Direct::Target::Bar);
    constexpr auto label=L"Задняя полоса 0414:7A5B MI_03";
    const bool present=bar.open(false);
    describeHid(report,bar,label);
    if(!present) {
        report.fault(bar.fault());
        report.line(L"Не найден однозначный HID с FF01/1, Feature=9 и Output=65. Записи не было.");
        return 2;
    }
    report.line(L"Узел найден. Пока проверены только свойства HID, без записи.");
    print(L"Формат статических команд проверен на 7A5A. Совместимость с 7A5B ещё не подтверждена.");
    print(L"Тест отправит только три временных цвета на 7A5B. Сохранение в память не запрашивается.");
    const auto choice=ask(L"1 — проверить полосу   2 — отключить её HID-режим в приложении   0 — выход",2,90);
    if(choice==2) return storeBar(false,report)?0:2;
    if(choice!=1) {
        report.line(L"Записи в устройство не было.");
        return 0;
    }
    if(!bar.open()) {
        report.fault(bar.fault());
        return 2;
    }
    if(!waitProbe(800)) return 1;
    constexpr const wchar_t* steps[]{L"Красный",L"Зелёный",L"Синий"};
    for(unsigned i=0;i<3;++i) {
        if(!active()) return 1;
        report.line(steps[i]);
        const auto frame=outputColors(fixedMode,probeColors[i],{},{},{},{},40);
        const auto delivery=bar.send(frame,active);
        report.line(L"Принято вызовов "+to_wstring(delivery.accepted)+L" из "+to_wstring(delivery.submitted));
        if(!delivery.ok()) { report.fault(bar.fault()); return 2; }
        if(!waitProbe(2000)) {report.line(L"Остановлено. Настройки не изменены.");return 1;}
    }
    bar.close();
    print(L"Подтвердите только если именно задняя полоса меняла все три цвета, а клавиатура и мышь не менялись.");
    const auto result=ask(L"1 — полоса работает отдельно   0 — нет или не уверен",1,90);
    if(result!=1) {report.line(L"Независимое управление не подтверждено. Настройки не изменены.");return 1;}
    return storeBar(true,report)?0:2;
}
void mouseResponses(Report& report,const Direct::Device& mouse) {
    for(const auto& r:mouse.responses()) {
        std::wostringstream o;
        o<<L"  Зона "<<r.zone<<L" · ";
        if(r.timedOut)o<<L"нет входного отчёта за 10 мс";
        else if(r.error)o<<L"ошибка входного отчёта "<<r.errorCode;
        else {
            o<<L"входной отчёт "<<r.bytes<<L" байт · начало ";
            for(size_t i=0;i<std::min<size_t>(r.bytes,r.prefix.size());++i)
                o<<std::hex<<std::setw(2)<<std::setfill(L'0')<<unsigned(r.prefix[i])<<L" ";
        }
        report.line(o.str());
    }
}
int mouseDirectTest(Report& report) {
    report.line(MouseControl::competingPrograms());
    Direct::Device mouse(Direct::Target::Gladius);
    const bool present=mouse.open(false);
    describeHid(report,mouse,L"Gladius II · 0B05:1845 MI_02");
    if(!present){report.fault(mouse.fault());return 2;}
    print(L"RGB-интерфейс мыши подтверждён по дескриптору. Сначала закройте другие программы управления RGB.");
    if(ask(L"1 — проверить три зоны мыши   0 — выход",1,90)!=1)return 0;
    if(!mouse.open()){report.fault(mouse.fault());return 2;}
    if(!waitProbe(800))return 1;
    constexpr const wchar_t* names[]{L"Логотип",L"Колесо",L"Основание"};
    for(unsigned i=0;i<3;++i) {
        if(!active())return 1;
        auto frame=outputColors(fixedMode,0,{},{},{},{},100);
        frame.mouse=isolate(i);
        report.line(wstring(L"Красный только на зоне: ")+names[i]);
        const auto d=mouse.send(frame,active);
        report.line(L"Выходных отчётов без ошибки Windows "+to_wstring(d.accepted)+L" из "+to_wstring(d.submitted));
        mouseResponses(report,mouse);
        if(!d.ok()){report.fault(mouse.fault());return 2;}
        if(!waitProbe(1600))return 1;
        if(ask(L"1 — горела указанная зона   0 — не совпадает / нет света",1,90)!=1){
            report.line(L"Независимая зона не подтверждена.");return 1;
        }
    }
    mouse.close();
    if(ask(L"1 — включить прямое управление мышью в приложении   0 — не сохранять",1,90)!=1)return 0;
    return storeDirect((Direct::selected()&keyboard)|Lighting::mouse,report)?0:2;
}
int directTest(Report& report) {
    report.line(L"Проверка HID · AORUS 16 BKF + ROG Gladius II");
    print(L"Перед началом закройте OpenRGB и остановите другие эффекты на этих устройствах.");
    print(L"Последний цвет может остаться после проверки. Команда сохранения в устройство не используется.");
    report.line(MouseControl::competingPrograms());
    const auto choice=ask(L"1 — клавиатура и мышь    2 — сброс HID    3 — задняя полоса    4 — только мышь и зоны    5 — прочитать все HID    0 — выход",5,90);
    if (choice==2) {const bool a=storeDirect(0,report);const bool b=storeBar(false,report);return a&&b?0:2;}
    if (choice==3) return barTest(report);
    if (choice==4) return mouseDirectTest(report);
    if (choice==5) {MouseControl::inventory([&](const std::wstring& row){report.line(row);});return 0;}
    if (choice!=1) {report.line(L"Отмена до отправки.");return 0;}
    Direct::Device keys(Direct::Target::Keys),pointer(Direct::Target::Gladius);
    constexpr const wchar_t* names[]{L"Клавиатура 0414:7A5A MI_03",L"Мышь 0B05:1845 MI_02"};
    Direct::Device* devices[]{&keys,&pointer};
    unsigned candidates=0;
    for (unsigned i=0;i<2;++i) {
        auto& device=*devices[i];
        const bool ok=device.open();
        describeHid(report,device,names[i]);
        if (!ok) report.fault(device.fault());
        else candidates|=1u<<i;
    }
    if (!candidates) {report.line(L"Нет доступных совместимых устройств. Записи не было.");return 2;}
    if (candidates!=3) report.line(L"Доступно только одно устройство. Проверим его отдельно.");
    print(L"Смотрите на устройства. Красный, зелёный, затем синий. Для остановки удерживайте Esc.");
    if (!waitProbe(800)) return 1;
    constexpr const wchar_t* steps[]{L"Красный",L"Зелёный",L"Синий"};
    for (unsigned step=0;step<3&&candidates;++step) {
        const auto frame=outputColors(fixedMode,probeColors[step],{},{},{},{},100);
        report.line(steps[step]);
        std::array<Delivery,2> replies{};
        std::array<long long,2> times{};
        for (unsigned i=0;i<2;++i) {
            if (!(candidates&(1u<<i))) continue;
            if (!active()) return 1;
            const auto t=steady_clock::now();
            replies[i]=devices[i]->send(frame,active);
            times[i]=duration_cast<milliseconds>(steady_clock::now()-t).count();
        }
        for (unsigned i=0;i<2;++i) {
            if (!(candidates&(1u<<i))) continue;
            const auto& d=replies[i];
            report.line(wstring(names[i])+L" · отчётов без ошибки Windows "+to_wstring(d.accepted)+
                        L" из "+to_wstring(d.submitted)+L" · "+to_wstring(times[i])+L" мс");
            if(i==1)mouseResponses(report,pointer);
            if (!d.ok()) {
                report.fault(devices[i]->fault());
                candidates&=~(1u<<i);
            }
        }
        if (!waitProbe(2000)) {report.line(L"Остановлено. Настройки не изменены.");return 1;}
    }
    keys.close();pointer.close();
    if (!candidates) {report.line(L"Нет завершённых серий. Настройки не изменены.");return 2;}
    print(L"Где вы увидели все три цвета по порядку? Выбор сохранит прямое управление для отмеченных устройств.");
    print(L"Для остальных проверяемых устройств вернутся прежние адаптеры. Настройка полосы не меняется. При сомнениях выберите 0.");
    int seen=ask(L"3 — оба устройства    1 — только клавиатура    2 — только мышь    0 — не сохранять",3,90);
    if (seen<=0 || (unsigned(seen)&candidates)!=unsigned(seen)) {
        report.line(L"Подтверждения нет или ответ противоречит результатам передачи. Настройки не изменены.");
        return 1;
    }
    report.line(L"Визуально подтверждено пользователем · "+to_wstring(seen));
    return storeDirect(unsigned(seen),report)?0:2;
}

int check(bool quick,bool direct=false) {
    DWORD mode=0;
    if (!GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE),&mode) ||
        !GetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE),&mode)) return 2;
    SetConsoleCtrlHandler(interrupt,TRUE);
    auto dir=rgbDirectory();
    if (dir.empty()) return 2;
    std::filesystem::create_directories(dir);
    auto path=dir/(direct?L"rgb-direct.txt":quick?L"rgb-auto.txt":L"rgb-check.txt");
    Report report;
    std::error_code ec;
    auto length=std::filesystem::file_size(path,ec);
    const bool append=!direct&&!quick&&!ec && length && length<256*1024;
    report.file.open(path,std::ios::binary|(append?std::ios::app:std::ios::trunc));
    if (!report.file) { print(L"Не удалось открыть журнал."); return 2; }
    if (append) report.file<<'\n';
    else report.file<<"\xef\xbb\xbf";
    SYSTEMTIME now{};
    GetLocalTime(&now);
    report.file<<now.wYear<<'-'<<now.wMonth<<'-'<<now.wDay<<' '<<now.wHour<<':'<<now.wMinute<<':'<<now.wSecond<<'\n';
    report.line(L"Taskbar Fix 2.0 · проверка RGB");
    print(L"Отчёт будет сохранён в "+path.wstring());
    RgbSession session;
    if (!session.acquire()) { report.line(L"Закройте Taskbar Fix через трей и запустите проверку снова."); return 2; }
    if (direct) return directTest(report);
    Lamps::Apartment com;
    if (!com.ready()) { report.line(L"Ошибка инициализации COM."); return 2; }
    report.line(isElevated()?L"Процесс с повышенными правами":L"Обычный процесс");
    LaptopTest laptop(report);
    laptop.inspect(com.runtime());
    const bool mousePresent=gladiusDetected();
    report.line(mousePresent?L"Gladius II · VID 0B05 PID 1845 MI_02 обнаружен":L"Gladius II · интерфейс MI_02 не найден");
    if (quick) {
        if (laptop.denied()&&active()) compareAccess(report);
        if (!mousePresent||!active()) return 2;
        return quickMouse(report,com.runtime())?0:1;
    }
    print(L"\nВыберите одну проверку. Для следующей запустите файл ещё раз.");
    print(L"1   Мышь · привязка трёх зон");
    print(L"2   Клавиатура · три зоны по очереди");
    print(L"3   Задняя полоса");
    print(L"4   Мышь и клавиатура · один красный цвет");
    int choice=ask(L"0   Закончить без изменения цвета. Esc останавливает проверку.",4,90);
    if (choice<1) { report.line(L"Проверка завершена без команд подсветки."); return 0; }
    report.line(L"Выбран тест "+to_wstring(choice));
    const bool useMouse=choice==1||choice==4;
    const bool bar=choice==3;
    if (useMouse&&!mousePresent) { report.line(L"Мышь недоступна. Команды не отправлены."); return 2; }
    if (choice!=1&&!laptop.usable(bar,choice==2)) {
        report.line(L"Нет адаптера для этой проверки. Команды не отправлены. Запустите Start_RGB.cmd.");
        if (choice==2&&laptop.usable(false,false)) report.line(L"Можно проверить общий цвет в режиме 4.");
        return 2;
    }
    if (useMouse) print(L"Aura может изменить эффекты всех устройств ASUS. После выхода SDK вернёт стандартный эффект.");
    if (choice!=1&&laptop.verified(bar))
        print(L"Будет использован проверенный профиль WMI. Последний цвет может сохраниться до смены в Control Center.");
    if (ask(L"Включить тестовый красный цвет на выбранных устройствах?   1 — да   0 — выйти",1)!=1) {
        report.line(L"Отмена до отправки."); return 0;
    }
    MouseTest mouseTest(report);
    bool ok=false;
    if (choice==1) ok=mouseTest.test();
    else if (choice==2||choice==3) ok=laptop.test(bar);
    else if (mouseTest.open()) {
        auto frame=outputColors(fixedMode,testRed,{},{},{},{},100);
        bool kbOK=false,mouseOK=false;
        dispatchFrame(laptop.verified(false),false,
            [&](auto issued){kbOK=laptop.apply(false,frame,issued);},
            [](auto){},
            [&]{if (active()) mouseOK=mouseTest.apply(frame.common,frame.mouse,false);});
        if (kbOK&&mouseOK&&active()) {
            int key=ask(L"Мышь и клавиатура светятся одним красным цветом?   1 — да   0 — нет",1);
            report.line(key==1?L"Пользователь подтвердил общий красный цвет.":key==0?L"Общий цвет не совпал.":L"Нет ответа.");
            ok=key==1;
        }
        mouseTest.release();
    }
    bool clean=!*mouseTest.aura.releaseFault().stage;
    report.line(ok&&clean?L"Выбранная проверка подтверждена пользователем.":L"Проверка не завершена или результат не подтверждён.");
    return ok&&clean?0:1;
}
} // namespace
int main(int argc,char** argv) {
    try {
        if (argc==2 && std::string_view(argv[1])=="--wmi-read-only") return readOnlyProbe();
        if (argc==2 && std::string_view(argv[1])=="--direct") return check(false,true);
        if (argc==1) return check(false);
        if (argc==2 && std::string_view(argv[1])=="--quick") return check(true);
        return 2;
    }
    catch (...) { print(L"Проверка прервана из-за ошибки Windows. См. последнюю строку отчёта."); return 2; }
}
