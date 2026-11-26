// BlueZ D-Bus 를 통해 Pi 를 BLE HID(HOGP) 주변기기로 노출하는 Transport 구현입니다(HID adapter, 외부 시스템 경계).
// HidAdapter 가 make_bluez_transport 로 만들고, HidWorker 가 keyboard·mouse 로 보고서를 보낸다.
// 이 파일은 GIO(gio-2.0)로 시스템 버스에 붙어 GATT 객체(HID·Device Information·Battery 서비스), LE 광고, 페어링 에이전트를
// 내보내고 BlueZ 에 등록한다. 보고서 전송은 특성의 PropertiesChanged(Value) 신호로 하며, BlueZ 가 이를 notify 로 바꿔 보낸다.
// 스레드: 전용 GLib 메인 루프 스레드가 BlueZ 의 메서드 호출(ReadValue·WriteValue·StartNotify 등)을 받고,
// HID 실행 스레드가 keyboard·mouse 를, adapter 서비스 스레드가 status 를 부른다. 공유 상태는 mutex_ 로 지킨다.
// 서비스·특성 경로, Report Map, Report ID, 장치 이름은 legacy/native/bluez.cpp(=ble_hid_io.py)와 한 글자도 다르지 않게 유지한다
// (바꾸면 Windows 의 GATT 캐시 초기화·재페어링이 필요). 옛 파일과 다른 점: 네임스페이스, stderr 대신 LogFn, 생성 함수 이름뿐이다.
#include "adapters/hid/transport.hpp"

#include <gio/gio.h>
#include <algorithm>
#include <exception>
#include <future>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

namespace pi::adapters {
namespace {

// BlueZ·D-Bus 의 버스 이름, 인터페이스 이름, 객체 경로 상수입니다.
// 같은 문자열을 여러 곳(등록·분기·정리)에서 쓰므로 오타로 호출이 조용히 어긋나지 않게 한 곳에 둡니다.
// root 는 이 앱이 내보내는 객체 트리의 뿌리이며 레거시 구현과 같은 경로다.
constexpr char bluez[] = "org.bluez";
constexpr char root[] = "/com/example/pi5bleabs";
constexpr char props[] = "org.freedesktop.DBus.Properties";
constexpr char objects[] = "org.freedesktop.DBus.ObjectManager";
constexpr char service[] = "org.bluez.GattService1";
constexpr char characteristic[] = "org.bluez.GattCharacteristic1";
constexpr char descriptor[] = "org.bluez.GattDescriptor1";
constexpr char advertisement[] = "org.bluez.LEAdvertisement1";
constexpr char agent[] = "org.bluez.Agent1";
constexpr char adapter_iface[] = "org.bluez.Adapter1";
constexpr char gatt_manager[] = "org.bluez.GattManager1";
constexpr char adv_manager[] = "org.bluez.LEAdvertisingManager1";
constexpr char agent_manager[] = "org.bluez.AgentManager1";
constexpr char bluez_path[] = "/org/bluez";
// adv_path 와 agent_path 는 광고 객체와 페어링 에이전트 객체의 경로입니다.
// GATT 속성과 같은 root 아래에 두되 attributes_ 표에는 넣지 않아, GetManagedObjects 에 GATT 객체만 나오게 합니다.
const std::string adv_path = std::string(root) + "/advertisement0";
const std::string agent_path = std::string(root) + "/agent";

// introspection 은 내보내는 D-Bus 인터페이스의 XML 정의입니다.
// GIO 가 이 정의로 메서드 인자·속성 타입을 검사하고 내보내며, managed_objects 가 인터페이스별 속성 목록을 여기서 읽습니다.
// BlueZ 가 부르는 메서드만 선언한다(특성 WriteValue·StartNotify·StopNotify, 광고 Release, 에이전트의 표시·인가 메서드).
constexpr char introspection[] = R"xml(<node>
<interface name='org.freedesktop.DBus.ObjectManager'>
 <method name='GetManagedObjects'><arg type='a{oa{sa{sv}}}' direction='out'/></method>
</interface>
<interface name='org.bluez.GattService1'>
 <property name='UUID' type='s' access='read'/><property name='Primary' type='b' access='read'/>
</interface>
<interface name='org.bluez.GattCharacteristic1'>
 <property name='UUID' type='s' access='read'/><property name='Service' type='o' access='read'/>
 <property name='Flags' type='as' access='read'/><property name='Value' type='ay' access='read'/>
 <property name='Notifying' type='b' access='read'/><property name='Descriptors' type='ao' access='read'/>
 <method name='ReadValue'><arg type='a{sv}' direction='in'/><arg type='ay' direction='out'/></method>
 <method name='WriteValue'><arg type='ay' direction='in'/><arg type='a{sv}' direction='in'/></method>
 <method name='StartNotify'/><method name='StopNotify'/>
</interface>
<interface name='org.bluez.GattDescriptor1'>
 <property name='UUID' type='s' access='read'/><property name='Characteristic' type='o' access='read'/>
 <property name='Flags' type='as' access='read'/>
 <method name='ReadValue'><arg type='a{sv}' direction='in'/><arg type='ay' direction='out'/></method>
</interface>
<interface name='org.bluez.LEAdvertisement1'>
 <property name='Type' type='s' access='read'/><property name='ServiceUUIDs' type='as' access='read'/>
 <property name='LocalName' type='s' access='read'/><property name='Appearance' type='q' access='read'/>
 <property name='Discoverable' type='b' access='read'/><method name='Release'/>
</interface>
<interface name='org.bluez.Agent1'>
 <method name='Release'/><method name='Cancel'/>
 <method name='RequestAuthorization'><arg type='o' direction='in'/></method>
 <method name='DisplayPinCode'><arg type='o' direction='in'/><arg type='s' direction='in'/></method>
 <method name='DisplayPasskey'><arg type='o' direction='in'/><arg type='u' direction='in'/><arg type='q' direction='in'/></method>
 <method name='RequestConfirmation'><arg type='o' direction='in'/><arg type='u' direction='in'/></method>
 <method name='AuthorizeService'><arg type='o' direction='in'/><arg type='s' direction='in'/></method>
</interface>
</node>)xml";

// Variant 는 GVariant 참조를 스코프가 끝날 때 unref 하는 소유 포인터입니다.
// 예외로 빠져나가는 경로(dbus_error)에서도 GVariant 가 새지 않게 하려는 것입니다.
using Variant = std::unique_ptr<GVariant, decltype(&g_variant_unref)>;

// uuid 는 Bluetooth SIG 16비트 짧은 UUID 를 128비트 문자열로 바꿉니다.
// BlueZ GATT 객체의 UUID 속성은 전체 형식을 기대하기 때문입니다. 예: "1812" → "00001812-0000-1000-8000-00805f9b34fb".
std::string uuid(std::string_view short_id) {
    return "0000" + std::string(short_id) + "-0000-1000-8000-00805f9b34fb";
}

// report_map 은 HID Report Map(Report Map 특성 0x2A4B 의 값)을 16진 문자열에서 바이트로 만듭니다.
// 호스트(Windows)가 이 서술자로 보고서 형식을 해석하므로 HidWorker 의 Keyboard·Mouse 바이트 배치와 정확히 맞아야 합니다.
// 구성(레거시 ble_hid_io.py 와 같다):
//   Report ID 1 키보드: modifier 8비트 + 예약 1바이트 + LED 5비트 출력(+3비트 패딩) + 키 배열 6개(0..0x65) → 입력 8바이트.
//   Report ID 2 상대 마우스: 버튼 3비트(+5비트 패딩) + X·Y·휠 각 8비트(-127..127) → 4바이트. 이 실행기는 보내지 않는다.
//   Report ID 3 절대 마우스: 버튼 3비트(+5비트 패딩) + X·Y 각 16비트(0..0x7fff) → 5바이트.
// Report Map 을 바꾸면 Windows 쪽 GATT 캐시 초기화나 재페어링이 필요하다.
std::vector<uint8_t> report_map() {
    constexpr char hex[] =
        "05010906a1018501050719e029e71500250175019508810295017508810195057501"
        "050819012905910295017503910195067508150025650507190029658100c0"
        "05010902a10185020901a10005091901290315002501950375018102950175058101"
        "05010930093109381581257f750895038106c0c0"
        "05010902a10185030901a10005091901290315002501950375018102950175058103"
        "050109300931150026ff7f751095028102c0c0";
    std::vector<uint8_t> bytes;
    // sizeof(hex)-1 은 끝의 NUL 을 뺀 글자 수다. 두 글자씩 한 바이트로 읽는다.
    for (size_t i = 0; i + 1 < sizeof(hex) - 1; i += 2)
        bytes.push_back(static_cast<uint8_t>(std::stoi(std::string(hex + i, 2), nullptr, 16)));
    return bytes;
}

// byte_array 는 바이트 버퍼를 D-Bus 'ay' GVariant 로 복사해 만듭니다.
// GATT Value 는 'ay' 로만 주고받으므로 보고서·읽기 응답을 같은 방식으로 만들려는 것입니다(floating 참조를 돌려준다).
GVariant* byte_array(const uint8_t* data, size_t size) {
    return g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, data, size, 1);
}

// strings 는 문자열 목록을 'as'(paths=true 면 객체 경로 목록 'ao') GVariant 로 만듭니다.
// Flags·ServiceUUIDs 는 'as', Descriptors 는 'ao' 라 타입이 달라 하나의 함수로 둘 다 만들려는 것입니다.
GVariant* strings(const std::vector<std::string>& value, bool paths = false) {
    std::vector<const char*> raw;
    for (const auto& item : value) raw.push_back(item.c_str());
    return paths ? g_variant_new_objv(raw.data(), raw.size()) : g_variant_new_strv(raw.data(), raw.size());
}

// dbus_error 는 GError 를 해제하고 작업 이름을 붙인 runtime_error 로 바꿉니다.
// GError 를 예외로 옮기면서 메모리를 놓치지 않게 하고, 연결 탭에 보이는 기동 오류에 어느 단계인지 남기려는 것입니다.
std::runtime_error dbus_error(const std::string& operation, GError* error) {
    std::string detail = error ? error->message : "D-Bus error";
    g_clear_error(&error);
    return std::runtime_error(operation + ": " + detail);
}

// Attribute 는 내보내는 GATT 객체(서비스·특성·서술자) 하나의 상태입니다.
// D-Bus 속성 조회와 BlueZ 의 읽기·쓰기·구독 요청에 같은 표(attributes_)로 답하려고 존재합니다.
// iface 는 인터페이스 이름, parent 는 소속 서비스·특성 경로, value 는 현재 값, notifying 은 호스트의 구독 여부다.
struct Attribute {
    const char* iface;
    std::string uuid;
    std::string parent;
    std::vector<std::string> flags;
    std::vector<uint8_t> value;
    std::vector<std::string> descriptors;
    bool notifying = false;
};

// Bluez 는 BlueZ GATT 서버·광고·에이전트를 등록하고 보고서를 notify 로 보내는 Transport 입니다.
// 별도 Python 프로세스(dbus-python) 없이 C++ 프로세스 안에서 보고서를 바로 보내 입력 지연을 줄이려고 존재합니다.
// 생성자는 등록이 모두 끝날 때까지 기다리고, 소멸자는 메인 루프를 멈춰 등록 해제·어댑터 설정 복원까지 마친다.
class Bluez final : public Transport {
public:
    // Bluez 는 GLib 메인 루프 스레드를 띄우고 그 스레드가 등록을 마칠 때까지 기다립니다.
    // 등록 실패(BlueZ 없음, 권한 없음, 어댑터 없음)를 생성자 예외로 돌려 HidAdapter 가 HidStatus.error 로 알리게 하려는 것입니다.
    // adapter 는 "hci0" 같은 이름이며 "/org/bluez/hci0" 경로로 바꿔 둔다. log 는 PIN 표시·정리 실패를 받는다.
    Bluez(std::string adapter, std::string name, LogFn log)
        : adapter_(std::string(bluez_path) + '/' + adapter), name_(std::move(name)), log_(std::move(log)) {
        std::promise<void> ready;
        auto started = ready.get_future();
        thread_ = std::thread(&Bluez::thread_main, this, std::move(ready));
        try { started.get(); }
        catch (...) { thread_.join(); throw; }
    }

    // ~Bluez 는 메인 루프 스레드에 종료를 요청하고 정리가 끝날 때까지 기다립니다.
    // GMainLoop 는 그 컨텍스트의 스레드에서 멈춰야 안전하므로 g_main_context_invoke 로 루프 스레드에서 quit 을 실행합니다.
    ~Bluez() override {
        g_main_context_invoke(context_, [](void* data) -> gboolean {
            g_main_loop_quit(static_cast<Bluez*>(data)->loop_);
            return G_SOURCE_REMOVE;
        }, this);
        thread_.join();
    }

    // keyboard 는 현재 프로토콜 모드에 맞는 키보드 특성(report 모드=Report ID 1, boot 모드=Boot Keyboard Input)으로 보고서를 보냅니다.
    // 모드가 바뀐 뒤 반대쪽 특성에 눌림이 남아 있으면 호스트가 키를 계속 누른 것으로 볼 수 있어, 먼저 빈 보고서로 비웁니다.
    // HID 실행 스레드에서 불린다. 반환은 notify 신호를 D-Bus 에 넘겼는지다(호스트 수신 확인이 아니다).
    bool keyboard(const Keyboard& report) override {
        std::lock_guard lock(mutex_);
        auto& inactive = attributes_.at(mode_ ? boot_keyboard_ : keyboard_);
        if (std::any_of(inactive.value.begin(), inactive.value.end(), [](uint8_t b) { return b != 0; }))
            emit(mode_ ? boot_keyboard_ : keyboard_, Keyboard{});
        return emit(mode_ ? keyboard_ : boot_keyboard_, report);
    }

    // mouse 는 절대좌표 마우스 특성(Report ID 3)으로 보고서를 보냅니다.
    // 부트 프로토콜에는 절대좌표 마우스가 없으므로 boot 모드에서는 버튼을 누르는 보고서를 거부(false)합니다.
    // boot 모드에서도 버튼이 0 인 보고서(이동·해제)는 보내는데, 해제가 실패로 기록되지 않게 하려는 것으로 보인다.
    bool mouse(const Mouse& report) override {
        std::lock_guard lock(mutex_);
        return (mode_ || report[0] == 0) && emit(mouse_, report);
    }

    // status 는 등록 상태와 특성별 구독(notify) 여부를 돌려줍니다.
    // 연결 탭이 호스트가 키보드·마우스를 구독했는지 보여 주게 하려는 것입니다(입력 ACK 는 아니다, PI_APP_README.md).
    // bus 가 닫혔거나 bluetoothd 가 바뀌면 running=false 이고 나머지도 false 가 된다.
    Json status() override {
        std::lock_guard lock(mutex_);
        const bool running = running_ && !g_dbus_connection_is_closed(bus_);
        return {{"running", running}, {"keyboard", running && attributes_.at(mode_ ? keyboard_ : boot_keyboard_).notifying},
                {"boot_keyboard", running && attributes_.at(boot_keyboard_).notifying},
                {"mouse", running && attributes_.at(relative_mouse_).notifying},
                {"boot_mouse", running && attributes_.at(boot_mouse_).notifying},
                {"absolute_mouse", running && mode_ && attributes_.at(mouse_).notifying},
                {"protocol_mode", mode_ ? "report" : "boot"}};
    }

private:
    // emit 은 특성 값을 바꾸고 PropertiesChanged(Value) 신호를 내보냅니다.
    // BlueZ 가 이 신호를 구독 중인 호스트에 GATT notification 으로 전달하는 것이 BlueZ 외부 GATT 서버의 notify 방식이기 때문입니다.
    // 호출자가 mutex_ 를 쥐고 있어야 한다. 등록 전·bluetoothd 교체 후·호스트 미구독이면 보내지 않고 false 를 돌려준다.
    // g_dbus_connection_emit_signal 은 스레드 안전해 HID 실행 스레드에서 직접 부른다.
    template<size_t N>
    bool emit(const std::string& path, const std::array<uint8_t, N>& report) {
        auto& attr = attributes_.at(path);
        if (!running_ || !attr.notifying) return false;
        attr.value.assign(report.begin(), report.end());
        GVariantBuilder changed;
        g_variant_builder_init(&changed, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&changed, "{sv}", "Value", byte_array(report.data(), report.size()));
        return g_dbus_connection_emit_signal(bus_, nullptr, path.c_str(), props, "PropertiesChanged",
            g_variant_new("(s@a{sv}@as)", characteristic, g_variant_builder_end(&changed), strings({})), nullptr);
    }

    // log 는 진단 한 줄을 log_ 로 넘깁니다.
    // 옛 pi_hid 의 stderr 출력을 앱 로그(msg::LogLine)로 옮기기 위한 것이고, log_ 가 비어 있으면(테스트) 버린다.
    void log(std::string line) const {
        if (log_) log_(std::move(line));
    }

    // build_attributes 는 HID·Device Information·Battery 서비스와 그 특성·서술자 표를 만듭니다.
    // 호스트가 HOGP 장치로 인식하려면 HID Information·Report Map·Protocol Mode·Control Point·Report·Boot 특성과
    // Device Information(PnP ID)·Battery 서비스가 필요하기 때문입니다. 경로·순서는 레거시 구현과 같게 유지한다.
    // 루프 스레드의 기동 단계에서 한 번만 불린다(등록 전이라 락이 필요 없다).
    void build_attributes() {
        // 0x1812=HID, 0x180A=Device Information, 0x180F=Battery 서비스다.
        const std::string hid = std::string(root) + "/service0";
        const std::string dis = std::string(root) + "/service1";
        const std::string battery = std::string(root) + "/service2";
        attributes_.emplace(hid, Attribute{service, uuid("1812"), {}, {}, {}, {}});
        attributes_.emplace(dis, Attribute{service, uuid("180a"), {}, {}, {}, {}});
        attributes_.emplace(battery, Attribute{service, uuid("180f"), {}, {}, {}, {}});
        // add 는 parent 아래 charN 경로로 특성을 더하고 그 경로를 돌려준다.
        auto add = [&](const std::string& parent, int index, const char* id, std::vector<std::string> flags,
                       std::vector<uint8_t> bytes) {
            const auto path = parent + "/char" + std::to_string(index);
            attributes_.emplace(path, Attribute{characteristic, uuid(id), parent, std::move(flags), std::move(bytes), {}});
            return path;
        };
        // reference 는 Report 특성에 Report Reference 서술자(0x2908, 값 = [Report ID, 종류 1=입력·2=출력])를 단다.
        // 같은 UUID(0x2A4D)의 Report 특성 여러 개를 호스트가 Report Map 의 어느 Report ID 와 짝짓는지 이 값으로 정한다.
        auto reference = [&](const std::string& path, uint8_t id, uint8_t type) {
            const auto desc = path + "/desc0";
            attributes_.emplace(desc, Attribute{descriptor, uuid("2908"), path, {"encrypt-read"}, {id, type}, {}});
            attributes_.at(path).descriptors.push_back(desc);
        };
        // 입력 보고서 특성의 공통 플래그다. encrypt-* 는 페어링(암호화)된 링크에서만 읽기·구독을 허용한다.
        const std::vector<std::string> notify{"encrypt-read", "notify", "encrypt-notify"};
        // HID Information(0x2A4A): bcdHID 1.11(0x0111, LE), 국가 코드 0, 플래그 0x02(normally connectable).
        add(hid, 0, "2a4a", {"encrypt-read"}, {0x11, 0x01, 0x00, 0x02});
        add(hid, 1, "2a4b", {"encrypt-read"}, report_map());
        // Protocol Mode(0x2A4E): 1=report, 0=boot. 호스트가 쓰면 method() 가 mode_ 를 바꾼다.
        protocol_ = add(hid, 2, "2a4e", {"encrypt-read", "encrypt-write", "write-without-response"}, {1});
        // HID Control Point(0x2A4C): suspend/exit suspend 를 받지만 이 구현은 값만 저장하고 따로 처리하지 않는다.
        add(hid, 3, "2a4c", {"write-without-response", "encrypt-write"}, {});
        // Report(0x2A4D) 특성들. 초기값 길이는 각 보고서 길이와 같다(키보드 8, 상대 마우스 4, 절대 마우스 5).
        keyboard_ = add(hid, 4, "2a4d", notify, std::vector<uint8_t>(8));
        relative_mouse_ = add(hid, 5, "2a4d", notify, std::vector<uint8_t>(4));
        mouse_ = add(hid, 6, "2a4d", notify, std::vector<uint8_t>(5));
        // 키보드 LED 출력 보고서(Report ID 1, 출력). 호스트가 Caps Lock 등 상태를 쓴다. 값은 저장만 한다.
        const auto led = add(hid, 7, "2a4d", {"encrypt-read", "encrypt-write", "write", "write-without-response"}, {0});
        reference(keyboard_, 1, 1);
        reference(relative_mouse_, 2, 1);
        reference(mouse_, 3, 1);
        reference(led, 1, 2);
        // Boot Keyboard Input(0x2A22, 8바이트)·Boot Mouse Input(0x2A33, 3바이트)·Boot Keyboard Output(0x2A32).
        // 호스트가 boot 모드로 바꿀 때를 위해 두는 것으로 보이며, 이 실행기는 boot 마우스로는 보내지 않는다.
        boot_keyboard_ = add(hid, 8, "2a22", notify, std::vector<uint8_t>(8));
        boot_mouse_ = add(hid, 9, "2a33", notify, std::vector<uint8_t>(3));
        add(hid, 10, "2a32", {"encrypt-write", "write", "write-without-response"}, {0});
        // PnP ID(0x2A50): 출처 0x02(USB-IF), VID 0x1D6B(Linux Foundation), PID 0x0001, 버전 0x0001(각 LE uint16).
        add(dis, 0, "2a50", {"encrypt-read"}, {0x02, 0x6b, 0x1d, 0x01, 0x00, 0x01, 0x00});
        // Battery Level(0x2A19): 100% 고정이다.
        add(battery, 0, "2a19", {"encrypt-read"}, {100});
    }

    // property 는 path 객체의 name 속성 값을 GVariant 로 만들어 돌려줍니다.
    // D-Bus 속성 조회(get_property)와 GetManagedObjects 가 같은 값을 보이게 하려고 한 곳에서 만듭니다.
    // 광고 객체는 attributes_ 에 없으므로 따로 답한다. 모르는 속성은 nullptr. 호출자가 mutex_ 를 쥐고 있어야 한다.
    GVariant* property(const std::string& path, const char* name) {
        const std::string_view key(name);
        if (path == adv_path) {
            if (key == "Type") return g_variant_new_string("peripheral");
            if (key == "ServiceUUIDs") return strings({"1812"});
            if (key == "LocalName") return g_variant_new_string(name_.c_str());
            // 0x03C0 = GAP Appearance "Generic HID".
            if (key == "Appearance") return g_variant_new_uint16(0x03c0);
            if (key == "Discoverable") return g_variant_new_boolean(true);
            return nullptr;
        }
        const auto& attr = attributes_.at(path);
        if (key == "UUID") return g_variant_new_string(attr.uuid.c_str());
        if (key == "Primary") return g_variant_new_boolean(true);
        if (key == "Service" || key == "Characteristic") return g_variant_new_object_path(attr.parent.c_str());
        if (key == "Flags") return strings(attr.flags);
        if (key == "Descriptors") return strings(attr.descriptors, true);
        if (key == "Value") return byte_array(attr.value.data(), attr.value.size());
        if (key == "Notifying") return g_variant_new_boolean(attr.notifying);
        return nullptr;
    }

    // managed_objects 는 GetManagedObjects 응답(모든 GATT 객체의 인터페이스·속성)을 만듭니다.
    // BlueZ 의 RegisterApplication 이 이 응답 하나로 서비스 트리 전체를 읽어 가기 때문입니다.
    // 각 인터페이스의 속성 목록은 introspection XML 에서 가져와 property() 로 채운다.
    GVariant* managed_objects() {
        GVariantBuilder list;
        g_variant_builder_init(&list, G_VARIANT_TYPE("a{oa{sa{sv}}}"));
        for (const auto& [path, attr] : attributes_) {
            GVariantBuilder interfaces, properties;
            g_variant_builder_init(&interfaces, G_VARIANT_TYPE("a{sa{sv}}"));
            g_variant_builder_init(&properties, G_VARIANT_TYPE("a{sv}"));
            const auto* info = g_dbus_node_info_lookup_interface(introspection_, attr.iface);
            for (auto p = info->properties; p && *p; ++p)
                g_variant_builder_add(&properties, "{sv}", (*p)->name, property(path, (*p)->name));
            g_variant_builder_add(&interfaces, "{s@a{sv}}", attr.iface, g_variant_builder_end(&properties));
            g_variant_builder_add(&list, "{o@a{sa{sv}}}", path.c_str(), g_variant_builder_end(&interfaces));
        }
        return g_variant_new("(@a{oa{sa{sv}}})", g_variant_builder_end(&list));
    }

    // method 는 내보낸 객체로 들어온 D-Bus 메서드 호출을 처리합니다(루프 스레드).
    // 시스템 버스의 다른 프로세스가 특성 값을 쓰거나 구독 상태를 바꾸지 못하게, 호출자가 현재 bluetoothd(owner_)일 때만 받습니다.
    // 처리: GetManagedObjects, 광고 Release(→ running_=false), 에이전트 메서드(PIN·passkey 를 stderr 로 표시하고 모두 수락),
    // 특성·서술자 ReadValue(offset 지원)·WriteValue(Protocol Mode 검증)·StartNotify/StopNotify.
    void method(const char* sender, const char* path, const char* iface, const char* method_name,
                GVariant* parameters, GDBusMethodInvocation* result) {
        std::lock_guard lock(mutex_);
        if (!sender || owner_ != sender) {
            g_dbus_method_invocation_return_dbus_error(result, "org.bluez.Error.NotPermitted", "BlueZ only");
            return;
        }
        const std::string_view role(iface), command(method_name);
        if (role == objects) {
            g_dbus_method_invocation_return_value(result, managed_objects());
        } else if (role == advertisement || role == agent) {
            // BlueZ 가 광고를 거둬 갔다(Release). 이후 보고서는 보내지 않는다.
            if (role == advertisement && command == "Release") running_ = false;
            // DisplayOnly 에이전트라 PIN·passkey 를 사용자에게 보여 주기만 한다. log 가 msg::LogLine 으로 앱 로그에 남긴다.
            // 두 번째 인자(index 1)가 PIN 문자열 또는 passkey 숫자다.
            if (role == agent && (command == "DisplayPinCode" || command == "DisplayPasskey" || command == "RequestConfirmation")) {
                Variant code(g_variant_get_child_value(parameters, 1), g_variant_unref);
                if (command == "DisplayPinCode") log(std::string("BLE PIN: ") + g_variant_get_string(code.get(), nullptr));
                else {
                    char text[32];
                    g_snprintf(text, sizeof text, "BLE passkey: %06u", g_variant_get_uint32(code.get()));
                    log(text);
                }
            }
            // 나머지 에이전트 요청(인가·확인)은 모두 성공으로 답해 수락한다. 페어링을 누구에게나 허용한다는 뜻이다.
            g_dbus_method_invocation_return_value(result, nullptr);
        } else {
            auto& attr = attributes_.at(path);
            if (command == "ReadValue") {
                // BlueZ 는 긴 값(Report Map)을 여러 번 나눠 읽으며 options 의 "offset" 으로 시작 위치를 준다.
                Variant options(g_variant_get_child_value(parameters, 0), g_variant_unref);
                guint16 offset = 0;
                g_variant_lookup(options.get(), "offset", "q", &offset);
                if (offset > attr.value.size()) {
                    g_dbus_method_invocation_return_dbus_error(result, "org.bluez.Error.InvalidOffset", "invalid read offset");
                    return;
                }
                const auto* start = attr.value.empty() ? nullptr : attr.value.data() + offset;
                g_dbus_method_invocation_return_value(result, g_variant_new("(@ay)", byte_array(start, attr.value.size() - offset)));
            } else if (command == "WriteValue") {
                // "write"·"encrypt-write"·"write-without-response" 중 하나라도 있어야 쓸 수 있다.
                if (std::none_of(attr.flags.begin(), attr.flags.end(), [](const auto& flag) { return flag.find("write") != std::string::npos; })) {
                    g_dbus_method_invocation_return_dbus_error(result, "org.bluez.Error.NotPermitted", "read only");
                    return;
                }
                Variant v(g_variant_get_child_value(parameters, 0), g_variant_unref);
                gsize size = 0;
                const auto* data = static_cast<const uint8_t*>(g_variant_get_fixed_array(v.get(), &size, 1));
                if (protocol_ == path) {
                    // Protocol Mode 는 1바이트 0(boot) 또는 1(report)만 유효하다.
                    if (size != 1 || data[0] > 1) {
                        g_dbus_method_invocation_return_dbus_error(result, "org.bluez.Error.Failed", "invalid HID protocol mode");
                        return;
                    }
                    mode_ = data[0];
                }
                if (size) attr.value.assign(data, data + size);
                else attr.value.clear();
                g_dbus_method_invocation_return_value(result, nullptr);
            } else {
                // 남은 메서드는 StartNotify/StopNotify 다(introspection 이 다른 이름을 막는다).
                // flags 에 "notify" 가 정확히 있어야 한다("encrypt-notify" 만으로는 안 된다).
                if (std::find(attr.flags.begin(), attr.flags.end(), "notify") == attr.flags.end()) {
                    g_dbus_method_invocation_return_dbus_error(result, "org.bluez.Error.NotSupported", "notifications unavailable");
                    return;
                }
                attr.notifying = command == "StartNotify";
                g_dbus_method_invocation_return_value(result, nullptr);
            }
        }
    }

    // call 은 D-Bus 메서드를 비동기로 부르고, 이 스레드의 컨텍스트에서 임시 루프를 돌려 응답을 기다립니다.
    // g_dbus_connection_call_sync 를 쓰면 기다리는 동안 우리 객체로 오는 호출(예: RegisterApplication 중 BlueZ 가 부르는
    // GetManagedObjects)을 처리하지 못해 교착될 수 있으므로, 같은 컨텍스트를 돌리며 기다리는 것으로 보입니다.
    // timeout 은 밀리초(기본 3초). 실패하면 method 이름을 붙인 runtime_error. args 는 floating 참조를 소비한다.
    Variant call(const char* connection, const std::string& path, const char* iface, const char* method,
                 GVariant* args, int timeout = 3000) {
        struct Reply { GMainLoop* loop; GVariant* result = nullptr; GError* error = nullptr; };
        Reply reply{g_main_loop_new(context_, false)};
        g_dbus_connection_call(bus_, connection, path.c_str(), iface, method, args, nullptr,
            G_DBUS_CALL_FLAGS_NONE, timeout, nullptr, [](GObject* source, GAsyncResult* result, gpointer data) {
                auto& reply = *static_cast<Reply*>(data);
                reply.result = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &reply.error);
                g_main_loop_quit(reply.loop);
            }, &reply);
        g_main_loop_run(reply.loop);
        g_main_loop_unref(reply.loop);
        if (!reply.result) throw dbus_error(method, reply.error);
        return Variant(reply.result, g_variant_unref);
    }

    // export_object 는 path 에 iface 인터페이스 객체를 시스템 버스로 내보냅니다.
    // BlueZ 가 GATT·광고·에이전트 객체를 D-Bus 로 호출하려면 먼저 등록돼 있어야 하기 때문입니다.
    // 메서드 호출은 method(), 속성 읽기는 property()(mutex_ 를 잡고)로 보낸다. 등록 id 는 정리 때 해제하려고 모아 둔다.
    void export_object(const std::string& path, const char* iface) {
        static const GDBusInterfaceVTable table{
            [](auto*, const gchar* sender, const gchar* path, const gchar* iface, const gchar* method,
               GVariant* args, GDBusMethodInvocation* result, gpointer data) {
                static_cast<Bluez*>(data)->method(sender, path, iface, method, args, result);
            },
            [](auto*, const gchar*, const gchar* path, const gchar*, const gchar* name, GError**, gpointer data) -> GVariant* {
                auto& self = *static_cast<Bluez*>(data);
                std::lock_guard lock(self.mutex_);
                return self.property(path, name);
            }, nullptr, {nullptr}
        };
        GError* error = nullptr;
        const auto id = g_dbus_connection_register_object(bus_, path.c_str(),
            g_dbus_node_info_lookup_interface(introspection_, iface), &table, this, nullptr, &error);
        if (!id) throw dbus_error("export " + path, error);
        exports_.push_back(id);
    }

    // thread_main 은 GLib 루프 스레드 본체로, 기동(버스 연결·객체 내보내기·어댑터 설정·등록) → 루프 → 정리를 합니다.
    // 기동이 끝나면 ready 로 생성자를 풀어 주고, 실패하면 정리를 마친 뒤 예외를 ready 로 넘깁니다.
    // 정리에서는 등록한 것만 역순으로 해제하고, 바꾼 어댑터 속성(Powered·Pairable·Discoverable·Alias)을 원래 값으로 되돌린다.
    // 정리 호출은 800ms 제한으로, 실패해도 stderr 에 남기고 계속한다(종료가 bluetoothd 응답에 묶이지 않게).
    void thread_main(std::promise<void> ready) {
        // 이 스레드 전용 컨텍스트를 기본으로 밀어 넣어, 내보낸 객체의 콜백과 call() 응답이 모두 이 스레드에서 돌게 한다.
        context_ = g_main_context_new();
        g_main_context_push_thread_default(context_);
        loop_ = g_main_loop_new(context_, false);
        std::map<std::string, Variant> original;
        bool registered_agent = false, registered_gatt = false, registered_adv = false;
        guint owner_watch = 0;
        std::exception_ptr startup_error;
        try {
            GError* error = nullptr;
            bus_ = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &error);
            if (!bus_) throw dbus_error("system bus", error);
            // 버스 연결이 끊겨도 프로세스를 끝내지 않는다. 대신 status 의 running 이 false 가 된다.
            g_dbus_connection_set_exit_on_close(bus_, false);
            // 지금 org.bluez 를 소유한 고유 이름(:1.xx)을 읽어 method() 의 호출자 검사에 쓴다.
            auto owner = call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "GetNameOwner", g_variant_new("(s)", bluez));
            const char* name = nullptr;
            g_variant_get(owner.get(), "(&s)", &name);
            owner_ = name;
            // bluetoothd 가 재시작되거나 사라지면(NameOwnerChanged, 세 번째 인자 = 새 소유자) 등록이 모두 사라진다.
            // 그때 running_ 과 구독 상태를 내려 보고서를 보내지 않게 한다. 다시 등록하지는 않으므로 연결 탭에서 HID 를 다시 시작해야 한다(HidControl Start 가 running=false 를 보고 다시 만든다).
            owner_watch = g_dbus_connection_signal_subscribe(bus_, "org.freedesktop.DBus",
                "org.freedesktop.DBus", "NameOwnerChanged", "/org/freedesktop/DBus", bluez,
                G_DBUS_SIGNAL_FLAGS_NONE, [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*,
                                             GVariant* parameters, gpointer data) {
                    auto& self = *static_cast<Bluez*>(data);
                    const gchar* next = nullptr;
                    g_variant_get_child(parameters, 2, "&s", &next);
                    std::lock_guard lock(self.mutex_);
                    if (self.owner_ == next) return;
                    self.running_ = false;
                    for (auto& item : self.attributes_) item.second.notifying = false;
                }, this, nullptr);
            introspection_ = g_dbus_node_info_new_for_xml(introspection, &error);
            if (!introspection_) throw dbus_error("GATT introspection", error);
            build_attributes();
            export_object(root, objects);
            for (const auto& [path, attr] : attributes_) export_object(path, attr.iface);
            export_object(adv_path, advertisement);
            export_object(agent_path, agent);
            // 어댑터를 켜고 페어링·검색 가능하게 하며 이름(Alias)을 장치 이름으로 바꾼다. 원래 값은 정리 때 되돌리려고 저장한다.
            for (const char* key : {"Powered", "Pairable", "Discoverable", "Alias"}) {
                auto response = call(bluez, adapter_, props, "Get", g_variant_new("(ss)", adapter_iface, key));
                GVariant* prior = nullptr;
                g_variant_get(response.get(), "(v)", &prior);
                original.emplace(key, Variant(prior, g_variant_unref));
                auto* value = std::string_view(key) == "Alias" ? g_variant_new_string(name_.c_str()) : g_variant_new_boolean(true);
                call(bluez, adapter_, props, "Set", g_variant_new("(ssv)", adapter_iface, key, value));
            }
            // DisplayOnly 능력으로 등록해 Pi 에 입력 장치가 없음을 알린다(passkey 는 표시만, method() 참고).
            call(bluez, bluez_path, agent_manager, "RegisterAgent", g_variant_new("(os)", agent_path.c_str(), "DisplayOnly"));
            registered_agent = true;
            call(bluez, bluez_path, agent_manager, "RequestDefaultAgent", g_variant_new("(o)", agent_path.c_str()));
            // 빈 options(a{sv}) 로 GATT 앱과 광고를 등록한다. 등록 중 BlueZ 가 GetManagedObjects 를 부른다(call() 참고).
            call(bluez, adapter_, gatt_manager, "RegisterApplication", g_variant_new("(o@a{sv})", root, g_variant_new_array(G_VARIANT_TYPE("{sv}"), nullptr, 0)));
            registered_gatt = true;
            call(bluez, adapter_, adv_manager, "RegisterAdvertisement", g_variant_new("(o@a{sv})", adv_path.c_str(), g_variant_new_array(G_VARIANT_TYPE("{sv}"), nullptr, 0)));
            registered_adv = true;
            {
                std::lock_guard lock(mutex_);
                running_ = true;
            }
            ready.set_value();
            // 소멸자가 quit 할 때까지 BlueZ 의 호출을 처리한다.
            g_main_loop_run(loop_);
        } catch (...) { startup_error = std::current_exception(); }

        {
            std::lock_guard lock(mutex_);
            running_ = false;
        }
        if (bus_) {
            if (owner_watch) g_dbus_connection_signal_unsubscribe(bus_, owner_watch);
            // cleanup 은 정리 호출 하나를 짧은 제한 시간으로 하고 실패를 로그로만 남긴다.
            auto cleanup = [&](const std::string& path, const char* iface, const char* method, GVariant* args) {
                try { call(bluez, path, iface, method, args, 800); }
                catch (const std::exception& error) { log(std::string("BLE cleanup: ") + error.what()); }
            };
            if (registered_adv) cleanup(adapter_, adv_manager, "UnregisterAdvertisement", g_variant_new("(o)", adv_path.c_str()));
            if (registered_gatt) cleanup(adapter_, gatt_manager, "UnregisterApplication", g_variant_new("(o)", root));
            if (registered_agent) cleanup(bluez_path, agent_manager, "UnregisterAgent", g_variant_new("(o)", agent_path.c_str()));
            // 설정의 역순으로 되돌린다. Powered 를 마지막에 두어 앞의 Set 이 꺼진 어댑터에서 실패하지 않게 하려는 것으로 보인다.
            for (const auto* key : {"Alias", "Discoverable", "Pairable", "Powered"}) {
                const auto it = original.find(key);
                if (it != original.end()) cleanup(adapter_, props, "Set", g_variant_new("(ssv)", adapter_iface, key, it->second.get()));
            }
            for (auto id : exports_) g_dbus_connection_unregister_object(bus_, id);
            g_object_unref(bus_);
        }
        if (introspection_) g_dbus_node_info_unref(introspection_);
        g_main_loop_unref(loop_);
        g_main_context_pop_thread_default(context_);
        g_main_context_unref(context_);
        // 정리를 다 한 뒤에 예외를 넘겨, 생성자가 다시 던질 때 루프 스레드가 이미 끝나 join 이 곧바로 돌아오게 한다.
        if (startup_error) ready.set_exception(startup_error);
    }

    // adapter_ 는 어댑터 객체 경로(/org/bluez/hciN), name_ 은 광고·Alias 에 쓰는 장치 이름이다.
    const std::string adapter_, name_;
    // log_ 는 진단 한 줄을 adapter 로 넘기는 함수다(옛 stderr). 비어 있으면 버린다.
    const LogFn log_;
    // owner_ 는 현재 bluetoothd 의 고유 버스 이름, 나머지는 build_attributes 가 정한 특성 경로다.
    std::string owner_, keyboard_, mouse_, relative_mouse_, boot_keyboard_, boot_mouse_, protocol_;
    // 경로 → GATT 객체 상태 표다. 루프 스레드(BlueZ 호출)와 HID 실행 스레드(emit)가 함께 쓰므로 mutex_ 로 지킨다.
    std::map<std::string, Attribute> attributes_;
    std::vector<guint> exports_;
    std::mutex mutex_;
    // running_ 은 등록이 살아 있어 보고서를 보낼 수 있는지다. 광고 Release·bluetoothd 교체·종료 때 false 가 된다.
    bool running_ = false;
    // mode_ 는 HID Protocol Mode 로 true=report(기본), false=boot 다. 호스트가 Protocol Mode 특성에 써서 바꾼다.
    bool mode_ = true;
    std::thread thread_;
    GDBusConnection* bus_ = nullptr;
    GDBusNodeInfo* introspection_ = nullptr;
    GMainContext* context_ = nullptr;
    GMainLoop* loop_ = nullptr;
};

} // namespace

// make_bluez_transport 는 Bluez 전송을 만들어 Transport 로 돌려줍니다.
// Bluez 클래스를 익명 네임스페이스에 숨겨 HidAdapter 가 GIO 헤더 없이 선언(transport.hpp)만으로 쓰게 하려는 것입니다.
std::unique_ptr<Transport> make_bluez_transport(const std::string& adapter, const std::string& name, LogFn log) {
    return std::make_unique<Bluez>(adapter, name, std::move(log));
}

} // namespace pi::adapters
