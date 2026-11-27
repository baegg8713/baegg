/*
 * [파일 개요] bluez_transport.cpp
 * (앱으로서 설명) Pi 를 노트북이 보기에 "Pi5-ABS-HID 라는 블루투스 키보드+마우스" 로 만드는 파일이다. 노트북(Windows)은 이것을
 *   평범한 무선 키보드/마우스로 페어링하므로, 노트북 쪽에는 어떤 프로그램도 설치할 필요 없이 Pi 가 거상에 입력을 넣을 수 있다.
 *   HidWorker 가 keyboard()/mouse() 로 보고서를 넘기면, 이 파일이 BLE 알림(notification)으로 노트북에 전달되게 한다.
 * (개발지식을 위한 설명) 배경 지식 지도
 *   - BLE(Bluetooth Low Energy) 장치는 GATT(Generic Attribute Profile) 서버로서 "서비스 → 특성(characteristic) → 서술자(descriptor)"
 *     트리를 노출한다. 각 항목은 UUID 로 종류를 나타낸다(예: 0x1812 = HID 서비스, 0x2A4D = Report 특성).
 *   - HOGP(HID over GATT Profile): BLE 위의 HID 규격. HID 서비스 안에 Report Map(보고서 형식 서술), Report(실제 입력 값),
 *     Protocol Mode(boot/report), HID Information, Control Point 특성을 둔다. 호스트는 Report 특성을 구독(notify)해 입력을 받는다.
 *   - Linux 의 블루투스 스택은 BlueZ(bluetoothd 데몬)이고, 앱은 D-Bus(프로세스 간 메시지 버스, 시스템 버스)로 BlueZ 와 대화한다.
 *     앱이 GATT 트리를 D-Bus 객체로 "내보내고(export)" BlueZ 에 RegisterApplication 하면, BlueZ 가 그 객체들을 읽어 실제 BLE 로 광고·응답한다.
 *   - GIO(GLib 의 I/O 라이브러리)가 D-Bus 클라이언트/서버 API 를 제공한다. GLib 은 GMainLoop(이벤트 루프) 위에서 콜백을 실행하므로
 *     이 파일은 전용 스레드에서 GMainLoop 을 돌린다.
 *   - GVariant 는 D-Bus 의 타입 있는 값(문자열 's', 바이트 배열 'ay', 사전 'a{sv}' 등)을 표현하는 GLib 타입이다.
 * (언어/문법 설명) C 라이브러리(GLib)를 C++ 에서 쓰는 요령이 많이 나온다: 참조 카운트 객체를 unique_ptr + 사용자 삭제자로 감싸기,
 *   캡처 없는 람다를 C 함수 포인터 콜백으로 넘기기, void* user_data 로 this 를 넘겨 static_cast 로 되돌리기, raw string literal.
 */
// BlueZ D-Bus 를 통해 Pi 를 BLE HID(HOGP) 주변기기로 노출하는 Transport 구현입니다(HID adapter, 외부 시스템 경계).
// HidAdapter 가 make_bluez_transport 로 만들고, HidWorker 가 keyboard·mouse 로 보고서를 보낸다.
// 이 파일은 GIO(gio-2.0)로 시스템 버스에 붙어 GATT 객체(HID·Device Information·Battery 서비스), LE 광고, 페어링 에이전트를
// 내보내고 BlueZ 에 등록한다. 보고서 전송은 특성의 PropertiesChanged(Value) 신호로 하며, BlueZ 가 이를 notify 로 바꿔 보낸다.
// 스레드: 전용 GLib 메인 루프 스레드가 BlueZ 의 메서드 호출(ReadValue·WriteValue·StartNotify 등)을 받고,
// HID 실행 스레드가 keyboard·mouse 를, adapter 서비스 스레드가 status 를 부른다. 공유 상태는 mutex_ 로 지킨다.
// 서비스·특성 경로, Report Map, Report ID, 장치 이름은 legacy/native/bluez.cpp(=ble_hid_io.py)와 한 글자도 다르지 않게 유지한다
// (바꾸면 Windows 의 GATT 캐시 초기화·재페어링이 필요). 옛 파일과 다른 점: 네임스페이스, stderr 대신 LogFn, 생성 함수 이름뿐이다.
#include "adapters/hid/transport.hpp"

#include <gio/gio.h>  // (개발지식을 위한 설명) GIO: GDBusConnection, GVariant, GMainLoop 등 D-Bus·이벤트 루프 API(pkg-config gio-2.0).
#include <algorithm>
#include <exception>
#include <future>  // (언어/문법 설명) std::promise/future: 루프 스레드의 '등록 완료/실패' 를 생성자에게 알리는 데 쓴다.
#include <map>  // (언어/문법 설명) std::map: 키 정렬된 사전(트리). 경로 → Attribute 표.
#include <mutex>
#include <stdexcept>
#include <string_view>  // (언어/문법 설명) string_view: 문자열을 복사 없이 가리키는 읽기 전용 뷰(C++17). const char* 와 == 비교하기 편하다.
#include <thread>
#include <vector>

namespace pi::adapters {
namespace {

// BlueZ·D-Bus 의 버스 이름, 인터페이스 이름, 객체 경로 상수입니다.
// 같은 문자열을 여러 곳(등록·분기·정리)에서 쓰므로 오타로 호출이 조용히 어긋나지 않게 한 곳에 둡니다.
// root 는 이 앱이 내보내는 객체 트리의 뿌리이며 레거시 구현과 같은 경로다.
// (개발지식을 위한 설명) D-Bus 용어: 버스 이름(org.bluez = bluetoothd 프로세스), 객체 경로(/org/bluez/hci0 같은 트리 주소),
// (개발지식을 위한 설명) 인터페이스(org.bluez.GattService1 같은 메서드·속성 묶음). 호출은 '버스이름 + 경로 + 인터페이스 + 메서드' 로 지정한다.
// (언어/문법 설명) constexpr char 배열: 컴파일 시간에 정해지는 문자열 상수. 익명 네임스페이스 안이라 이 파일 전용이다.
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
const std::string adv_path = std::string(root) + "/advertisement0";  // (언어/문법 설명) std::string + 연산은 constexpr 이 아니어서 const std::string 전역으로 둔다(프로그램 시작 때 초기화).
const std::string agent_path = std::string(root) + "/agent";

// introspection 은 내보내는 D-Bus 인터페이스의 XML 정의입니다.
// GIO 가 이 정의로 메서드 인자·속성 타입을 검사하고 내보내며, managed_objects 가 인터페이스별 속성 목록을 여기서 읽습니다.
// BlueZ 가 부르는 메서드만 선언한다(특성 WriteValue·StartNotify·StopNotify, 광고 Release, 에이전트의 표시·인가 메서드).
// (개발지식을 위한 설명) introspection XML 은 D-Bus 객체가 '나는 이런 메서드·속성을 가진다' 고 밝히는 표준 형식이다.
// (개발지식을 위한 설명) 타입 문자: s=문자열, b=bool, o=객체 경로, q=uint16, u=uint32, y=바이트, a=배열, {}=사전 항목, v=variant.
// (개발지식을 위한 설명) 예) a{oa{sa{sv}}} = '객체경로 → (인터페이스 → (속성이름 → 값))' 사전. GetManagedObjects 의 응답 모양이다.
// (언어/문법 설명) R"xml( ... )xml" 은 raw string literal: 안의 따옴표·역슬래시를 이스케이프 없이 그대로 쓴다. xml 은 구분자 이름일 뿐이다.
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
// (개발지식을 위한 설명) GLib 객체는 참조 카운트로 수명을 관리한다(ref/unref). 직접 unref 를 잊으면 메모리가 샌다.
// (언어/문법 설명) unique_ptr<T, 삭제자타입>: 스코프를 벗어날 때 delete 대신 지정한 함수(g_variant_unref)를 부른다.
// (언어/문법 설명) decltype(&g_variant_unref) 는 '그 함수 포인터의 타입'. 생성할 때 Variant(ptr, g_variant_unref) 처럼 함수를 넘긴다.
using Variant = std::unique_ptr<GVariant, decltype(&g_variant_unref)>;

// uuid 는 Bluetooth SIG 16비트 짧은 UUID 를 128비트 문자열로 바꿉니다.
// BlueZ GATT 객체의 UUID 속성은 전체 형식을 기대하기 때문입니다. 예: "1812" → "00001812-0000-1000-8000-00805f9b34fb".
// (개발지식을 위한 설명) Bluetooth SIG 가 정한 16비트 UUID 는 '기본 UUID(0000xxxx-0000-1000-8000-00805f9b34fb)' 의 xxxx 자리에 들어가는 축약형이다.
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
/*
 * (앱으로서 설명) 노트북이 페어링 직후 읽어 가는 '이 장치가 보내는 보고서의 설계도'. HidWorker 가 만드는 8바이트 키보드·5바이트 절대 마우스
 *   보고서가 여기 정의와 일치해야 Windows 가 바이트를 키·좌표로 올바르게 해석한다. 이 값을 바꾸면 노트북에서 장치를 지우고 다시 페어링해야 한다.
 * (개발지식을 위한 설명) HID Report Descriptor 는 '항목(item)' 바이트열이다. 예: 05 01 = Usage Page(Generic Desktop), 09 06 = Usage(Keyboard),
 *   a1 01 = Collection(Application), 85 01 = Report ID 1, 75 08 = Report Size 8비트, 95 06 = Report Count 6, 81 00 = Input(Data,Array),
 *   26 ff 7f = Logical Maximum 32767, 81 02 = Input(Data,Var,Abs) ← 절대좌표, c0 = End Collection.
 *   절대 마우스는 0x7fff(32767)까지의 16비트 X/Y 이므로 hid_worker.cpp 의 absolute_axis 와 범위가 맞는다.
 * (언어/문법 설명) 16진 문자열을 두 글자씩 std::stoi(…, nullptr, 16) 로 읽어 바이트로 바꾼다. 인접한 문자열 리터럴은 컴파일러가 하나로 이어 붙인다.
 */
std::vector<uint8_t> report_map() {
    constexpr char hex[] =
        "05010906a1018501050719e029e71500250175019508810295017508810195057501"
        "050819012905910295017503910195067508150025650507190029658100c0"
        "05010902a10185020901a10005091901290315002501950375018102950175058101"
        "05010930093109381581257f750895038106c0c0"
        "05010902a10185030901a10005091901290315002501950375018102950175058103"
        "050109300931150026ff7f751095028102c0c0";
    std::vector<uint8_t> bytes;  // (언어/문법 설명) uint8_t(std:: 없이)는 <cstdint> 가 전역 이름도 제공해서 쓸 수 있다.
    // sizeof(hex)-1 은 끝의 NUL 을 뺀 글자 수다. 두 글자씩 한 바이트로 읽는다.
    for (size_t i = 0; i + 1 < sizeof(hex) - 1; i += 2)
        bytes.push_back(static_cast<uint8_t>(std::stoi(std::string(hex + i, 2), nullptr, 16)));
    return bytes;
}

// byte_array 는 바이트 버퍼를 D-Bus 'ay' GVariant 로 복사해 만듭니다.
// GATT Value 는 'ay' 로만 주고받으므로 보고서·읽기 응답을 같은 방식으로 만들려는 것입니다(floating 참조를 돌려준다).
// (개발지식을 위한 설명) 'floating 참조': 새로 만든 GVariant 는 주인이 없는 상태이고, 다른 GVariant/호출에 넘기면 그쪽이 소유권을 가져간다(따로 unref 하지 않는다).
GVariant* byte_array(const uint8_t* data, size_t size) {
    return g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, data, size, 1);
}

// strings 는 문자열 목록을 'as'(paths=true 면 객체 경로 목록 'ao') GVariant 로 만듭니다.
// Flags·ServiceUUIDs 는 'as', Descriptors 는 'ao' 라 타입이 달라 하나의 함수로 둘 다 만들려는 것입니다.
GVariant* strings(const std::vector<std::string>& value, bool paths = false) {  // (언어/문법 설명) bool paths = false: 기본 인자. strings(v) 처럼 생략하면 false.
    std::vector<const char*> raw;
    for (const auto& item : value) raw.push_back(item.c_str());
    return paths ? g_variant_new_objv(raw.data(), raw.size()) : g_variant_new_strv(raw.data(), raw.size());  // (언어/문법 설명) raw.data(): vector 내부 배열의 첫 원소 포인터(C API 에 넘길 때 쓴다).
}

// dbus_error 는 GError 를 해제하고 작업 이름을 붙인 runtime_error 로 바꿉니다.
// GError 를 예외로 옮기면서 메모리를 놓치지 않게 하고, 연결 탭에 보이는 기동 오류에 어느 단계인지 남기려는 것입니다.
// (개발지식을 위한 설명) GLib 오류 처리 관례: 함수가 GError** 에 오류 객체를 채워 주고, 받은 쪽이 g_clear_error 로 해제한다. 여기서 C++ 예외로 번역한다.
std::runtime_error dbus_error(const std::string& operation, GError* error) {
    std::string detail = error ? error->message : "D-Bus error";
    g_clear_error(&error);
    return std::runtime_error(operation + ": " + detail);
}

// Attribute 는 내보내는 GATT 객체(서비스·특성·서술자) 하나의 상태입니다.
// D-Bus 속성 조회와 BlueZ 의 읽기·쓰기·구독 요청에 같은 표(attributes_)로 답하려고 존재합니다.
// iface 는 인터페이스 이름, parent 는 소속 서비스·특성 경로, value 는 현재 값, notifying 은 호스트의 구독 여부다.
// (앱으로서 설명) 우리가 노트북에 보여 주는 GATT 항목 하나(서비스/특성/서술자). 키보드 Report 특성이라면 value 가 마지막으로 보낸 8바이트이고,
// (앱으로서 설명) notifying 은 노트북이 그 특성을 구독 중인가(=입력을 받을 준비가 됐는가)이다. 연결 탭의 '키보드/마우스 구독' 표시가 이것이다.
struct Attribute {
    const char* iface;  // (언어/문법 설명) const char* 로 인터페이스 이름 상수를 가리킨다(소유하지 않음).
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
/*
 * (앱으로서 설명) Bluez 는 Transport 의 실제 BLE 구현이다. 생성 = 블루투스 켜기·광고 시작·GATT 등록, 소멸 = 등록 해제·어댑터 설정 원복.
 * (개발지식을 위한 설명) 스레드 구조
 *   - GLib 루프 스레드(thread_main): D-Bus 연결, 객체 내보내기, BlueZ 등록, 이후 BlueZ 가 부르는 메서드(ReadValue/StartNotify...) 처리, 종료 정리.
 *   - HID 실행 스레드: keyboard()/mouse() → emit() → g_dbus_connection_emit_signal (GIO 가 스레드 안전하다고 보장).
 *   - HidAdapter 서비스 스레드: status().
 *   세 스레드가 공유하는 attributes_/running_/mode_ 는 mutex_ 하나로 지킨다.
 *   보고서 전송은 '특성 Value 속성이 바뀌었다(PropertiesChanged)' 는 D-Bus 신호로 하고, BlueZ 가 이를 구독 중인 호스트에 GATT notify 로 바꿔 보낸다.
 * (언어/문법 설명) 익명 네임스페이스 안의 final 클래스. 바깥에는 make_bluez_transport 팩토리만 보인다.
 */
class Bluez final : public Transport {
public:
    // Bluez 는 GLib 메인 루프 스레드를 띄우고 그 스레드가 등록을 마칠 때까지 기다립니다.
    // 등록 실패(BlueZ 없음, 권한 없음, 어댑터 없음)를 생성자 예외로 돌려 HidAdapter 가 HidStatus.error 로 알리게 하려는 것입니다.
    // adapter 는 "hci0" 같은 이름이며 "/org/bluez/hci0" 경로로 바꿔 둔다. log 는 PIN 표시·정리 실패를 받는다.
    Bluez(std::string adapter, std::string name, LogFn log)
        : adapter_(std::string(bluez_path) + '/' + adapter), name_(std::move(name)), log_(std::move(log)) {  // (언어/문법 설명) 생성자 초기화 목록: "/org/bluez" + '/' + "hci0" 으로 어댑터 객체 경로를 만든다.
        std::promise<void> ready;
        auto started = ready.get_future();
        thread_ = std::thread(&Bluez::thread_main, this, std::move(ready));  // (언어/문법 설명) 스레드 시작 인자로 멤버 함수 포인터, this, 이동한 promise 를 넘긴다.
        try { started.get(); }  // (언어/문법 설명) future::get(): 루프 스레드가 set_value 하면 돌아오고, set_exception 하면 그 예외를 여기서 다시 던진다.
        catch (...) { thread_.join(); throw; }
    }

    // ~Bluez 는 메인 루프 스레드에 종료를 요청하고 정리가 끝날 때까지 기다립니다.
    // GMainLoop 는 그 컨텍스트의 스레드에서 멈춰야 안전하므로 g_main_context_invoke 로 루프 스레드에서 quit 을 실행합니다.
    ~Bluez() override {
        // (개발지식을 위한 설명) g_main_context_invoke: 지정한 컨텍스트(루프 스레드)에서 콜백을 실행하도록 예약한다. 다른 스레드의 루프를 안전하게 멈추는 방법.
        // (언어/문법 설명) 캡처 없는 람다는 일반 C 함수 포인터로 변환될 수 있어 GLib 콜백으로 넘길 수 있다. this 는 void* data 로 넘기고 static_cast 로 되돌린다.
        g_main_context_invoke(context_, [](void* data) -> gboolean {
            g_main_loop_quit(static_cast<Bluez*>(data)->loop_);
            return G_SOURCE_REMOVE;  // (개발지식을 위한 설명) G_SOURCE_REMOVE: 이 콜백을 한 번만 실행하고 소스에서 제거하라는 뜻.
        }, this);
        thread_.join();
    }

    // keyboard 는 현재 프로토콜 모드에 맞는 키보드 특성(report 모드=Report ID 1, boot 모드=Boot Keyboard Input)으로 보고서를 보냅니다.
    // 모드가 바뀐 뒤 반대쪽 특성에 눌림이 남아 있으면 호스트가 키를 계속 누른 것으로 볼 수 있어, 먼저 빈 보고서로 비웁니다.
    // HID 실행 스레드에서 불린다. 반환은 notify 신호를 D-Bus 에 넘겼는지다(호스트 수신 확인이 아니다).
    // (앱으로서 설명) 대부분의 경우 mode_=true(report 모드)라 Report ID 1 특성으로 보낸다. 일부 호스트(BIOS 등)가 boot 모드로 바꾸면 Boot Keyboard 특성으로 보낸다.
    bool keyboard(const Keyboard& report) override {
        std::lock_guard lock(mutex_);
        auto& inactive = attributes_.at(mode_ ? boot_keyboard_ : keyboard_);
        if (std::any_of(inactive.value.begin(), inactive.value.end(), [](uint8_t b) { return b != 0; }))  // (언어/문법 설명) std::any_of: 범위에 조건을 만족하는 원소가 하나라도 있으면 true.
            emit(mode_ ? boot_keyboard_ : keyboard_, Keyboard{});  // (언어/문법 설명) Keyboard{}: 0 으로 채운 8바이트 = '아무 키도 안 누름' 보고서.
        return emit(mode_ ? keyboard_ : boot_keyboard_, report);
    }

    // mouse 는 절대좌표 마우스 특성(Report ID 3)으로 보고서를 보냅니다.
    // 부트 프로토콜에는 절대좌표 마우스가 없으므로 boot 모드에서는 버튼을 누르는 보고서를 거부(false)합니다.
    // boot 모드에서도 버튼이 0 인 보고서(이동·해제)는 보내는데, 해제가 실패로 기록되지 않게 하려는 것으로 보인다.
    bool mouse(const Mouse& report) override {
        std::lock_guard lock(mutex_);
        return (mode_ || report[0] == 0) && emit(mouse_, report);  // (언어/문법 설명) && 단락 평가: 앞이 false 면 emit 을 아예 부르지 않는다.
    }

    // status 는 등록 상태와 특성별 구독(notify) 여부를 돌려줍니다.
    // 연결 탭이 호스트가 키보드·마우스를 구독했는지 보여 주게 하려는 것입니다(입력 ACK 는 아니다, PI_APP_README.md).
    // bus 가 닫혔거나 bluetoothd 가 바뀌면 running=false 이고 나머지도 false 가 된다.
    Json status() override {
        std::lock_guard lock(mutex_);
        const bool running = running_ && !g_dbus_connection_is_closed(bus_);  // (개발지식을 위한 설명) D-Bus 연결이 닫혔으면(bluetoothd/dbus 재시작 등) 등록이 살아 있어도 보낼 수 없다.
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
    // (언어/문법 설명) template<size_t N>: 배열 길이를 템플릿 인자로 받아 8바이트 Keyboard 와 5바이트 Mouse 를 한 함수로 처리한다.
    // (언어/문법 설명) 호출 시 N 은 인자 타입(std::array<uint8_t, 8>)에서 자동 추론된다.
    template<size_t N>
    bool emit(const std::string& path, const std::array<uint8_t, N>& report) {
        auto& attr = attributes_.at(path);  // (언어/문법 설명) map::at: 키가 없으면 std::out_of_range 예외(operator[] 와 달리 새 항목을 만들지 않는다).
        if (!running_ || !attr.notifying) return false;
        attr.value.assign(report.begin(), report.end());
        GVariantBuilder changed;  // (개발지식을 위한 설명) GVariantBuilder: 배열·사전 GVariant 를 원소 하나씩 쌓아 만드는 도구.
        g_variant_builder_init(&changed, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&changed, "{sv}", "Value", byte_array(report.data(), report.size()));
        return g_dbus_connection_emit_signal(bus_, nullptr, path.c_str(), props, "PropertiesChanged",
            g_variant_new("(s@a{sv}@as)", characteristic, g_variant_builder_end(&changed), strings({})), nullptr);  // (개발지식을 위한 설명) PropertiesChanged(인터페이스, 바뀐 속성 a{sv}, 무효화된 속성 as). 형식 문자열의 @ 는 '이미 만든 GVariant 를 그대로 넣는다'.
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
    /*
     * (앱으로서 설명) 노트북이 이 장치를 'HID 키보드/마우스' 로 인식하는 데 필요한 GATT 트리를 만든다.
     *   service0 HID(0x1812): char0 HID Information, char1 Report Map, char2 Protocol Mode, char3 Control Point,
     *     char4 키보드 입력 Report(ID 1), char5 상대 마우스 Report(ID 2, 미사용), char6 절대 마우스 Report(ID 3), char7 키보드 LED 출력 Report,
     *     char8 Boot Keyboard Input, char9 Boot Mouse Input, char10 Boot Keyboard Output.
     *   service1 Device Information(0x180A): PnP ID.    service2 Battery(0x180F): 배터리 100%.
     * (개발지식을 위한 설명) 플래그 encrypt-read/encrypt-notify 는 '페어링·암호화된 링크에서만' 읽기·구독을 허용한다. HOGP 규격상 HID 는 암호화가 요구된다.
     *   같은 UUID(0x2A4D)의 Report 특성이 여럿이므로 각 Report 에 Report Reference 서술자(0x2908)를 달아 'Report ID, 입력/출력' 을 알린다.
     * (언어/문법 설명) 지역 람다 add/reference 가 [&] 로 attributes_ 를 캡처한다. map::emplace 는 키와 값을 제자리에서 만들어 넣는다.
     */
    void build_attributes() {
        // 0x1812=HID, 0x180A=Device Information, 0x180F=Battery 서비스다.
        const std::string hid = std::string(root) + "/service0";
        const std::string dis = std::string(root) + "/service1";
        const std::string battery = std::string(root) + "/service2";
        attributes_.emplace(hid, Attribute{service, uuid("1812"), {}, {}, {}, {}});  // (언어/문법 설명) Attribute{...} 집합체 초기화: 필드 순서대로 iface, uuid, parent, flags, value, descriptors.
        attributes_.emplace(dis, Attribute{service, uuid("180a"), {}, {}, {}, {}});
        attributes_.emplace(battery, Attribute{service, uuid("180f"), {}, {}, {}, {}});
        // add 는 parent 아래 charN 경로로 특성을 더하고 그 경로를 돌려준다.
        auto add = [&](const std::string& parent, int index, const char* id, std::vector<std::string> flags,  // (언어/문법 설명) 람다의 반환 타입은 return path; 에서 std::string 으로 추론된다.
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
        keyboard_ = add(hid, 4, "2a4d", notify, std::vector<uint8_t>(8));  // (언어/문법 설명) std::vector<uint8_t>(8): 0 으로 채운 8개짜리 벡터(괄호 생성자). {8} 이면 원소 하나(8)라 의미가 다르니 주의.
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
    // (개발지식을 위한 설명) D-Bus 클라이언트(BlueZ)가 Properties.Get 이나 GetManagedObjects 로 속성을 물으면 여기서 GVariant 를 만들어 답한다.
    GVariant* property(const std::string& path, const char* name) {
        const std::string_view key(name);
        if (path == adv_path) {
            if (key == "Type") return g_variant_new_string("peripheral");  // (앱으로서 설명) 광고 종류 peripheral: '연결을 받는 주변기기' 로 광고한다.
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
    // (개발지식을 위한 설명) ObjectManager.GetManagedObjects: 객체 트리 전체를 한 번에 돌려주는 표준 메서드. BlueZ 는 이 응답으로 GATT 서비스 구조를 파악한다.
    GVariant* managed_objects() {
        GVariantBuilder list;
        g_variant_builder_init(&list, G_VARIANT_TYPE("a{oa{sa{sv}}}"));
        for (const auto& [path, attr] : attributes_) {  // (언어/문법 설명) 구조적 바인딩으로 map 의 (키, 값) 쌍을 path, attr 로 꺼낸다.
            GVariantBuilder interfaces, properties;
            g_variant_builder_init(&interfaces, G_VARIANT_TYPE("a{sa{sv}}"));
            g_variant_builder_init(&properties, G_VARIANT_TYPE("a{sv}"));
            const auto* info = g_dbus_node_info_lookup_interface(introspection_, attr.iface);
            for (auto p = info->properties; p && *p; ++p)  // (언어/문법 설명) C 스타일 NULL 종료 포인터 배열 순회: p 가 가리키는 원소가 nullptr 이 될 때까지.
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
    /*
     * (앱으로서 설명) 노트북과 연결되면 BlueZ 가 노트북 대신 이 메서드들을 부른다: Report Map 읽기(ReadValue), 입력 구독 시작(StartNotify),
     *   Protocol Mode 쓰기(WriteValue), 페어링 때 PIN/passkey 표시(Agent). PIN 은 'BLE PIN: …' 로그로 UI 로그 창에 뜬다.
     * (개발지식을 위한 설명) 시스템 버스는 누구나 메시지를 보낼 수 있으므로 sender 가 현재 bluetoothd 의 고유 이름(owner_)인지 검사한다(간단한 접근 제어).
     *   응답은 g_dbus_method_invocation_return_value(성공) 또는 return_dbus_error(오류 이름 + 메시지) 중 정확히 하나를 해야 한다.
     * (언어/문법 설명) string_view 로 감싸 const char* 를 == 로 내용 비교한다(포인터 비교가 아니라 문자열 비교가 된다).
     */
    void method(const char* sender, const char* path, const char* iface, const char* method_name,
                GVariant* parameters, GDBusMethodInvocation* result) {
        std::lock_guard lock(mutex_);
        if (!sender || owner_ != sender) {  // (언어/문법 설명) std::string != const char* 는 문자열 내용 비교다.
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
                    char text[32];  // (언어/문법 설명) 고정 크기 C 문자 배열 버퍼. g_snprintf 가 크기를 넘지 않게 쓴다.
                    g_snprintf(text, sizeof text, "BLE passkey: %06u", g_variant_get_uint32(code.get()));  // (언어/문법 설명) %06u: 6자리, 빈자리는 0 으로 채운 부호 없는 정수(passkey 는 000000~999999).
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
                g_variant_lookup(options.get(), "offset", "q", &offset);  // (개발지식을 위한 설명) a{sv} 사전에서 키 offset 을 'q'(uint16) 타입으로 찾는다. 없으면 offset 은 0 그대로.
                if (offset > attr.value.size()) {
                    g_dbus_method_invocation_return_dbus_error(result, "org.bluez.Error.InvalidOffset", "invalid read offset");
                    return;
                }
                const auto* start = attr.value.empty() ? nullptr : attr.value.data() + offset;
                g_dbus_method_invocation_return_value(result, g_variant_new("(@ay)", byte_array(start, attr.value.size() - offset)));
            } else if (command == "WriteValue") {
                // "write"·"encrypt-write"·"write-without-response" 중 하나라도 있어야 쓸 수 있다.
                if (std::none_of(attr.flags.begin(), attr.flags.end(), [](const auto& flag) { return flag.find("write") != std::string::npos; })) {  // (언어/문법 설명) 제네릭 람다(const auto& flag)와 std::none_of. string::npos 는 '찾지 못함' 값.
                    g_dbus_method_invocation_return_dbus_error(result, "org.bluez.Error.NotPermitted", "read only");
                    return;
                }
                Variant v(g_variant_get_child_value(parameters, 0), g_variant_unref);
                gsize size = 0;
                const auto* data = static_cast<const uint8_t*>(g_variant_get_fixed_array(v.get(), &size, 1));  // (언어/문법 설명) static_cast<const uint8_t*>: void 포인터(gconstpointer)를 바이트 포인터로 바꾼다.
                if (protocol_ == path) {
                    // Protocol Mode 는 1바이트 0(boot) 또는 1(report)만 유효하다.
                    if (size != 1 || data[0] > 1) {
                        g_dbus_method_invocation_return_dbus_error(result, "org.bluez.Error.Failed", "invalid HID protocol mode");
                        return;
                    }
                    mode_ = data[0];
                }
                if (size) attr.value.assign(data, data + size);  // (언어/문법 설명) assign(시작, 끝): 포인터 범위로 벡터 내용을 교체한다.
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
    /*
     * (개발지식을 위한 설명) 재진입(reentrancy) 교착 회피 기법. RegisterApplication 을 부르면 BlueZ 가 '응답하기 전에' 우리에게
     *   GetManagedObjects 를 되묻는다. 그런데 같은 스레드가 동기 호출로 막혀 있으면 그 질문에 답할 수 없어 서로 기다리게 된다(교착).
     *   그래서 비동기 호출을 걸고, 같은 GMainContext 로 임시 GMainLoop 을 돌리며 기다린다. 기다리는 동안에도 우리 객체로 오는 호출이 처리된다.
     * (언어/문법 설명) 함수 안 지역 struct Reply 에 결과를 모으고, 그 주소를 user_data 로 넘긴다. 콜백은 캡처 없는 람다(→ C 함수 포인터).
     */
    Variant call(const char* connection, const std::string& path, const char* iface, const char* method,
                 GVariant* args, int timeout = 3000) {
        struct Reply { GMainLoop* loop; GVariant* result = nullptr; GError* error = nullptr; };  // (언어/문법 설명) 함수 안에 정의한 지역 타입. 기본 멤버 초기값을 가진 집합체.
        Reply reply{g_main_loop_new(context_, false)};
        g_dbus_connection_call(bus_, connection, path.c_str(), iface, method, args, nullptr,
            G_DBUS_CALL_FLAGS_NONE, timeout, nullptr, [](GObject* source, GAsyncResult* result, gpointer data) {
                auto& reply = *static_cast<Reply*>(data);
                reply.result = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &reply.error);
                g_main_loop_quit(reply.loop);
            }, &reply);
        g_main_loop_run(reply.loop);  // (개발지식을 위한 설명) 콜백이 g_main_loop_quit 할 때까지 이 스레드에서 이벤트를 처리하며 기다린다.
        g_main_loop_unref(reply.loop);
        if (!reply.result) throw dbus_error(method, reply.error);
        return Variant(reply.result, g_variant_unref);
    }

    // export_object 는 path 에 iface 인터페이스 객체를 시스템 버스로 내보냅니다.
    // BlueZ 가 GATT·광고·에이전트 객체를 D-Bus 로 호출하려면 먼저 등록돼 있어야 하기 때문입니다.
    // 메서드 호출은 method(), 속성 읽기는 property()(mutex_ 를 잡고)로 보낸다. 등록 id 는 정리 때 해제하려고 모아 둔다.
    void export_object(const std::string& path, const char* iface) {
        // (개발지식을 위한 설명) GDBusInterfaceVTable: 내보낸 객체로 온 '메서드 호출 / 속성 읽기 / 속성 쓰기' 를 처리할 C 콜백 3개의 표.
        // (언어/문법 설명) static const 지역 변수: 처음 한 번만 초기화되고 이후 모든 export_object 호출이 같은 표를 공유한다(스레드 안전한 초기화 보장, C++11).
        // (언어/문법 설명) 람다 매개변수에 auto* 를 쓴 제네릭 람다도 캡처가 없으면 함수 포인터로 변환될 때 타입이 결정된다.
        static const GDBusInterfaceVTable table{
            [](auto*, const gchar* sender, const gchar* path, const gchar* iface, const gchar* method,
               GVariant* args, GDBusMethodInvocation* result, gpointer data) {
                static_cast<Bluez*>(data)->method(sender, path, iface, method, args, result);
            },
            [](auto*, const gchar*, const gchar* path, const gchar*, const gchar* name, GError**, gpointer data) -> GVariant* {
                auto& self = *static_cast<Bluez*>(data);
                std::lock_guard lock(self.mutex_);
                return self.property(path, name);
            }, nullptr, {nullptr}  // (언어/문법 설명) 속성 쓰기 콜백은 nullptr(속성을 쓸 수 없음), 마지막 {nullptr} 은 예약 필드 패딩.
        };
        GError* error = nullptr;
        const auto id = g_dbus_connection_register_object(bus_, path.c_str(),  // (개발지식을 위한 설명) 등록 id 를 돌려받아 정리 때 g_dbus_connection_unregister_object 로 해제한다.
            g_dbus_node_info_lookup_interface(introspection_, iface), &table, this, nullptr, &error);
        if (!id) throw dbus_error("export " + path, error);
        exports_.push_back(id);
    }

    // thread_main 은 GLib 루프 스레드 본체로, 기동(버스 연결·객체 내보내기·어댑터 설정·등록) → 루프 → 정리를 합니다.
    // 기동이 끝나면 ready 로 생성자를 풀어 주고, 실패하면 정리를 마친 뒤 예외를 ready 로 넘깁니다.
    // 정리에서는 등록한 것만 역순으로 해제하고, 바꾼 어댑터 속성(Powered·Pairable·Discoverable·Alias)을 원래 값으로 되돌린다.
    // 정리 호출은 800ms 제한으로, 실패해도 stderr 에 남기고 계속한다(종료가 bluetoothd 응답에 묶이지 않게).
    /*
     * (앱으로서 설명) '블루투스 연결 / 광고' 를 누르면 실제로 일어나는 일이 이 함수에 순서대로 있다:
     *   시스템 버스 연결 → bluetoothd 고유 이름 확인 → GATT·광고·에이전트 객체 내보내기 → 어댑터 켜기(Powered/Pairable/Discoverable/Alias)
     *   → 에이전트 등록(DisplayOnly) → GATT 앱 등록 → 광고 등록 → (생성자에게 성공 알림) → 이벤트 루프 → (종료 시) 역순 정리·설정 원복.
     * (개발지식을 위한 설명) '얻은 자원만 해제' 패턴: registered_* 플래그로 어디까지 성공했는지 기록하고, 정리 때 성공한 것만 역순으로 푼다.
     *   g_main_context_push_thread_default 로 이 스레드 전용 컨텍스트를 기본으로 만들어, GIO 비동기 콜백이 이 스레드에서 돌게 한다.
     *   NameOwnerChanged 신호 구독으로 bluetoothd 재시작을 감지한다(재시작되면 등록이 모두 사라지므로 running_=false).
     * (언어/문법 설명) std::exception_ptr startup_error: catch(...) 에서 current_exception() 으로 예외를 보관했다가, 정리를 마친 뒤 promise 로 넘긴다.
     */
    void thread_main(std::promise<void> ready) {
        // 이 스레드 전용 컨텍스트를 기본으로 밀어 넣어, 내보낸 객체의 콜백과 call() 응답이 모두 이 스레드에서 돌게 한다.
        context_ = g_main_context_new();
        g_main_context_push_thread_default(context_);
        loop_ = g_main_loop_new(context_, false);
        std::map<std::string, Variant> original;  // (언어/문법 설명) 원래 어댑터 속성 값을 Variant(unique_ptr) 로 보관한다. map 이 사라질 때 자동 unref.
        bool registered_agent = false, registered_gatt = false, registered_adv = false;
        guint owner_watch = 0;
        std::exception_ptr startup_error;  // (언어/문법 설명) exception_ptr: 예외 객체를 가리키는 공유 핸들. 나중에 다시 던지거나 다른 스레드로 넘길 수 있다.
        try {
            GError* error = nullptr;
            bus_ = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &error);  // (개발지식을 위한 설명) 시스템 버스(G_BUS_TYPE_SYSTEM) 에 동기 연결. BlueZ 는 세션 버스가 아니라 시스템 버스에 있다.
            if (!bus_) throw dbus_error("system bus", error);
            // 버스 연결이 끊겨도 프로세스를 끝내지 않는다. 대신 status 의 running 이 false 가 된다.
            g_dbus_connection_set_exit_on_close(bus_, false);
            // 지금 org.bluez 를 소유한 고유 이름(:1.xx)을 읽어 method() 의 호출자 검사에 쓴다.
            auto owner = call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "GetNameOwner", g_variant_new("(s)", bluez));
            const char* name = nullptr;
            g_variant_get(owner.get(), "(&s)", &name);  // (개발지식을 위한 설명) 형식 "(&s)" 의 & 는 복사 없이 GVariant 내부 문자열을 가리키라는 뜻(Variant 가 살아 있는 동안만 유효).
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
            for (const auto& [path, attr] : attributes_) export_object(path, attr.iface);  // (언어/문법 설명) map 순회는 키(경로) 정렬 순서다.
            export_object(adv_path, advertisement);
            export_object(agent_path, agent);
            // 어댑터를 켜고 페어링·검색 가능하게 하며 이름(Alias)을 장치 이름으로 바꾼다. 원래 값은 정리 때 되돌리려고 저장한다.
            for (const char* key : {"Powered", "Pairable", "Discoverable", "Alias"}) {  // (언어/문법 설명) const char* 초기화 목록을 도는 범위 기반 for.
                auto response = call(bluez, adapter_, props, "Get", g_variant_new("(ss)", adapter_iface, key));
                GVariant* prior = nullptr;
                g_variant_get(response.get(), "(v)", &prior);
                original.emplace(key, Variant(prior, g_variant_unref));
                auto* value = std::string_view(key) == "Alias" ? g_variant_new_string(name_.c_str()) : g_variant_new_boolean(true);  // (언어/문법 설명) auto* : 포인터 타입 추론(GVariant*)을 명시적으로 드러낸다.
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
            g_main_loop_run(loop_);  // (앱으로서 설명) 여기서 노트북 연결·구독·보고서 신호를 처리하며 앱이 끝날 때까지(소멸자의 quit) 머문다.
        } catch (...) { startup_error = std::current_exception(); }

        {
            std::lock_guard lock(mutex_);
            running_ = false;
        }
        if (bus_) {
            if (owner_watch) g_dbus_connection_signal_unsubscribe(bus_, owner_watch);
            // cleanup 은 정리 호출 하나를 짧은 제한 시간으로 하고 실패를 로그로만 남긴다.
            auto cleanup = [&](const std::string& path, const char* iface, const char* method, GVariant* args) {  // (언어/문법 설명) [&] 람다 안의 try/catch: 정리 단계 하나가 실패해도 나머지 정리를 계속한다.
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
            g_object_unref(bus_);  // (개발지식을 위한 설명) g_bus_get_sync 가 준 연결 참조를 돌려준다.
        }
        if (introspection_) g_dbus_node_info_unref(introspection_);
        g_main_loop_unref(loop_);
        g_main_context_pop_thread_default(context_);
        g_main_context_unref(context_);
        // 정리를 다 한 뒤에 예외를 넘겨, 생성자가 다시 던질 때 루프 스레드가 이미 끝나 join 이 곧바로 돌아오게 한다.
        if (startup_error) ready.set_exception(startup_error);  // (언어/문법 설명) promise::set_exception: 생성자의 future.get() 이 이 예외를 다시 던진다.
    }

    // adapter_ 는 어댑터 객체 경로(/org/bluez/hciN), name_ 은 광고·Alias 에 쓰는 장치 이름이다.
    const std::string adapter_, name_;
    // log_ 는 진단 한 줄을 adapter 로 넘기는 함수다(옛 stderr). 비어 있으면 버린다.
    const LogFn log_;
    // owner_ 는 현재 bluetoothd 의 고유 버스 이름, 나머지는 build_attributes 가 정한 특성 경로다.
    std::string owner_, keyboard_, mouse_, relative_mouse_, boot_keyboard_, boot_mouse_, protocol_;  // (언어/문법 설명) 한 선언에 같은 타입 멤버 여러 개.
    // 경로 → GATT 객체 상태 표다. 루프 스레드(BlueZ 호출)와 HID 실행 스레드(emit)가 함께 쓰므로 mutex_ 로 지킨다.
    std::map<std::string, Attribute> attributes_;
    std::vector<guint> exports_;
    std::mutex mutex_;
    // running_ 은 등록이 살아 있어 보고서를 보낼 수 있는지다. 광고 Release·bluetoothd 교체·종료 때 false 가 된다.
    bool running_ = false;
    // mode_ 는 HID Protocol Mode 로 true=report(기본), false=boot 다. 호스트가 Protocol Mode 특성에 써서 바꾼다.
    bool mode_ = true;
    std::thread thread_;
    // (개발지식을 위한 설명) 아래 GLib C 포인터들은 thread_main 이 만들고 thread_main 끝에서 해제한다(소유자는 루프 스레드).
    GDBusConnection* bus_ = nullptr;
    GDBusNodeInfo* introspection_ = nullptr;
    GMainContext* context_ = nullptr;
    GMainLoop* loop_ = nullptr;
};

} // namespace

// make_bluez_transport 는 Bluez 전송을 만들어 Transport 로 돌려줍니다.
// Bluez 클래스를 익명 네임스페이스에 숨겨 HidAdapter 가 GIO 헤더 없이 선언(transport.hpp)만으로 쓰게 하려는 것입니다.
// (개발지식을 위한 설명) Pimpl/팩토리 효과: transport.hpp 는 GIO 를 include 하지 않으므로 HidAdapter 쪽 컴파일이 GLib 에 의존하지 않는다.
std::unique_ptr<Transport> make_bluez_transport(const std::string& adapter, const std::string& name, LogFn log) {
    return std::make_unique<Bluez>(adapter, name, std::move(log));  // (언어/문법 설명) unique_ptr<Bluez> 는 unique_ptr<Transport> 로 암묵 변환된다(파생 → 기반 포인터).
}

} // namespace pi::adapters
