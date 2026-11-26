#!/usr/bin/env python3
"""Raspberry Pi 5 BLE HOGP(HID over GATT) 의 옛 파이썬 참조 구현입니다.

계층: HID(장치 전송). 통합 앱은 이 모듈이 아니라 C++ 실행기 native/pi_hid 를
pi_app/native_hid.py 로 부른다. 이 파일은 BlueZ D-Bus 로 같은 HID 서비스를 띄우는 방법의 기록이다.

공개 클래스: BleHidController. 이 모듈은 CLI·HTTP 서버·GUI 를 띄우지 않는다.
필요: Raspberry Pi OS, BlueZ, dbus-python, gi(GLib). 시스템 D-Bus 권한으로 실행해야 한다.
호출 관계: BleHidController 가 hid_sequence.HidSequenceEngine 으로 시퀀스를 검증·실행하고,
엔진이 만든 보고(report) 바이트를 GLib 스레드에서 PiHID 의 GATT 특성 notify 로 보낸다.
"""
from __future__ import annotations
import threading
import time
from concurrent.futures import Future
from typing import Any, Callable

import dbus
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib

from hid_sequence import HidSequenceEngine, KEY_PULSE_MS, SequenceResult

# BlueZ 와 D-Bus 표준 인터페이스 이름, 이 앱이 등록할 객체 경로입니다.
# 오타가 나면 BlueZ 가 객체를 찾지 못해 등록이 조용히 실패하므로 한 곳에 상수로 모았다.
# ROOT 는 GATT 애플리케이션 루트 경로이고, ADAPTER 는 기본 어댑터(hci0) 경로다(현재 코드에서는 쓰이지 않는다).
BLUEZ = 'org.bluez'
OM = 'org.freedesktop.DBus.ObjectManager'
PROP = 'org.freedesktop.DBus.Properties'
GATT_SVC = 'org.bluez.GattService1'
GATT_CHR = 'org.bluez.GattCharacteristic1'
GATT_DESC = 'org.bluez.GattDescriptor1'
GATT_MANAGER = 'org.bluez.GattManager1'
ADV_MANAGER = 'org.bluez.LEAdvertisingManager1'
ADV = 'org.bluez.LEAdvertisement1'
AGENT_MANAGER = 'org.bluez.AgentManager1'
AGENT = 'org.bluez.Agent1'
ROOT = '/com/example/pi5bleabs'
ADAPTER = '/org/bluez/hci0'


def barray(value):
    """barray 는 바이트열을 D-Bus 바이트 배열(signature 'ay')로 바꿉니다.

    BlueZ 는 Value 를 'ay' 로만 받으므로, 파이썬 bytes 를 그대로 넘기면 타입이 맞지 않는다.
    """
    return dbus.Array([dbus.Byte(x) for x in value], signature='y')


def iid(hex_string):
    """iid 는 Bluetooth SIG 16비트 짧은 UUID 를 128비트 전체 UUID 로 바꿉니다.

    BlueZ GATT 객체의 UUID 속성은 전체 형식 문자열을 기대한다.
    예: '1812' → '00001812-0000-1000-8000-00805f9b34fb'.
    """
    return f'0000{hex_string.lower()}-0000-1000-8000-00805f9b34fb'


# HID 서비스 하나에 키보드와 마우스 최상위 컬렉션 두 개를 둔다:
# Report ID 1: 키보드, 8바이트(HOGP Report 값에는 Report ID 가 들어가지 않는다)
# Report ID 2: 기존 상대 좌표 마우스, 4바이트
# Report ID 3: 절대 좌표 마우스, 5바이트(버튼 + X uint16 + Y uint16)
# Windows 의 HID/GATT 가 절대 좌표 마우스를 인식하는지는 실제 하드웨어에서 확인해야 한다.
# Report Map 을 바꾼 뒤에는 Windows GATT 캐시 초기화 또는 재페어링이 필요하다.
# KEYBOARD_REPORT_MAP 은 표준 부트 키보드 형태(수정키 8비트 + 예약 1바이트 + LED 5비트 출력 + 키 6개, 키 범위 0..0x65)다.
KEYBOARD_REPORT_MAP = bytes.fromhex('''
05 01 09 06 A1 01 85 01
05 07 19 E0 29 E7 15 00 25 01 75 01 95 08 81 02
95 01 75 08 81 01
95 05 75 01 05 08 19 01 29 05 91 02
95 01 75 03 91 01
95 06 75 08 15 00 25 65 05 07 19 00 29 65 81 00
C0
''')
# MOUSE_REPORT_MAP 은 상대 좌표 마우스(버튼 3개 + X·Y·휠 각 부호 있는 8비트, -127..127)입니다.
# 부트 프로토콜 마우스와 앞 3바이트가 같아 boot 모드에서는 report[:3] 만 보내면 된다(send_mouse).
MOUSE_REPORT_MAP = bytes.fromhex('''
05 01 09 02 A1 01 85 02
09 01 A1 00
05 09 19 01 29 03 15 00 25 01 95 03 75 01 81 02
95 01 75 05 81 01
05 01 09 30 09 31 09 38 15 81 25 7F 75 08 95 03 81 06
C0 C0
''')
# 별도의 독립 마우스 컬렉션: 16비트 절대 좌표 축 두 개(0..32767).
# Application Mouse / Physical Pointer / 버튼 3개 / X,Y absolute(81 02 = Data,Var,Abs).
# 상대 이동은 Windows 포인터 가속 때문에 목표 픽셀에 정확히 닿지 않으므로 절대 좌표를 따로 둔 것으로 보인다.
ABS_MOUSE_REPORT_MAP = bytes.fromhex('''
05 01 09 02 A1 01 85 03
09 01 A1 00
05 09 19 01 29 03 15 00 25 01 95 03 75 01 81 02
95 01 75 05 81 03
05 01 09 30 09 31 15 00 26 FF 7F 75 10 95 02 81 02
C0 C0
''')
# REPORT_MAP 은 HID Report Map 특성(0x2A4B)에 실을 세 컬렉션의 연결입니다.
# 호스트는 이 한 덩어리로 Report ID 1·2·3 의 형식을 알게 되므로 순서·내용을 바꾸면 재페어링이 필요하다.
REPORT_MAP = KEYBOARD_REPORT_MAP + MOUSE_REPORT_MAP + ABS_MOUSE_REPORT_MAP


class Application(dbus.service.Object):
    """Application 은 BlueZ 에 등록하는 GATT 애플리케이션 루트 객체입니다.

    BlueZ GattManager1.RegisterApplication 은 루트의 ObjectManager.GetManagedObjects 로
    서비스·특성·디스크립터 트리를 한 번에 읽어 가므로, 이 객체가 그 목록을 내준다.
    """
    def __init__(self, bus):
        """__init__ 은 ROOT 경로에 객체를 내보내고 빈 서비스 목록을 만듭니다.

        서비스는 PiHID 가 만든 뒤 services 에 직접 덧붙인다(등록 전에 채워져 있어야 한다).
        """
        super().__init__(bus, ROOT)
        self.services = []

    @dbus.service.method(OM, out_signature='a{oa{sa{sv}}}')
    def GetManagedObjects(self):
        """GetManagedObjects 는 서비스·특성·디스크립터의 경로→속성 사전을 돌려줍니다.

        BlueZ 가 등록 시 이 응답만으로 GATT DB 를 만들기 때문에 빠진 객체는 호스트에 보이지 않는다.
        """
        managed = {}
        for service in self.services:
            managed[dbus.ObjectPath(service.path)] = service.props()
            for ch in service.characteristics:
                managed[dbus.ObjectPath(ch.path)] = ch.props()
                for d in ch.descriptors:
                    managed[dbus.ObjectPath(d.path)] = d.props()
        return managed


class Service(dbus.service.Object):
    """Service 는 GATT 주 서비스 하나(예: HID 0x1812)를 D-Bus 객체로 나타냅니다.

    BlueZ 는 서비스·특성을 각각 별도 D-Bus 객체로 요구하므로 경로 규칙(ROOT/serviceN)을 여기서 정한다.
    """
    def __init__(self, bus, index, uuid):
        """__init__ 은 index 로 경로를 정하고 짧은 UUID 를 전체 UUID 로 바꿔 둡니다.

        같은 ROOT 아래 경로가 겹치면 D-Bus 내보내기가 실패하므로 index 를 경로에 넣는다.
        """
        self.path = f'{ROOT}/service{index}'
        super().__init__(bus, self.path)
        self.uuid = iid(uuid)
        self.characteristics = []

    def add(self, bus, uuid, flags, initial=b'', write_callback=None):
        """add 는 이 서비스 아래에 특성을 하나 만들어 덧붙이고 돌려줍니다.

        특성 경로 번호를 현재 개수로 정해야 GetManagedObjects 순서와 경로가 어긋나지 않는다.
        write_callback 이 None 이면 쓰기 요청을 NotPermitted 로 거절한다(Characteristic.WriteValue).
        """
        ch = Characteristic(bus, self, len(self.characteristics), uuid,
                            flags, initial, write_callback)
        self.characteristics.append(ch)
        return ch

    def props(self):
        """props 는 GattService1 속성 사전(UUID, Primary)을 돌려줍니다.

        GetManagedObjects 와 Properties.GetAll 이 같은 값을 내도록 한 곳에서 만든다.
        """
        return {GATT_SVC: {'UUID': dbus.String(self.uuid),
                           'Primary': dbus.Boolean(True)}}

    @dbus.service.method(PROP, in_signature='s', out_signature='a{sv}')
    def GetAll(self, iface):
        """GetAll 은 D-Bus Properties.GetAll 요청에 서비스 속성을 돌려줍니다.

        다른 인터페이스를 물으면 ValueError 로 거절해 잘못된 질의가 빈 값으로 통과하지 않게 한다.
        """
        if iface != GATT_SVC:
            raise ValueError(iface)
        return self.props()[GATT_SVC]


class Characteristic(dbus.service.Object):
    """Characteristic 은 GATT 특성 하나와 그 값·notify 상태를 가집니다.

    HID 입력 보고는 호스트가 notify 를 구독한 특성에 PropertiesChanged(Value) 를 내야 전달되므로,
    구독 여부(notifying)를 함께 들고 있다가 send 에서 확인한다.
    """
    def __init__(self, bus, service, index, uuid, flags, initial, onwrite):
        """__init__ 은 특성 경로·UUID·flag·초기값·쓰기 콜백을 저장합니다.

        초기값은 호스트가 구독 전에 ReadValue 로 읽을 수 있어야 하므로 bytes 로 보관한다.
        """
        self.path = f'{service.path}/char{index}'
        super().__init__(bus, self.path)
        self.service = service
        self.uuid = iid(uuid)
        self.flags = flags
        self.value = bytes(initial)
        self.onwrite = onwrite
        self.notifying = False
        self.descriptors = []

    def add_desc(self, bus, uuid, value, flags=('read',)):
        """add_desc 는 이 특성 아래에 디스크립터(예: Report Reference 0x2908)를 덧붙입니다.

        같은 UUID(0x2A4D)의 Report 특성이 여럿이라 호스트는 Report Reference 로 Report ID·종류를 구분한다.
        """
        desc = Descriptor(bus, self, len(self.descriptors), uuid, value, flags)
        self.descriptors.append(desc)
        return desc

    def props(self):
        """props 는 GattCharacteristic1 속성 사전을 돌려줍니다.

        GetManagedObjects 와 GetAll 이 같은 내용을 내도록 한 곳에서 만든다.
        """
        return {GATT_CHR: {
            'Service': dbus.ObjectPath(self.service.path),
            'UUID': dbus.String(self.uuid),
            'Flags': dbus.Array(self.flags, signature='s'),
            'Descriptors': dbus.Array([dbus.ObjectPath(d.path) for d in self.descriptors], signature='o'),
            'Value': barray(self.value),
        }}

    @dbus.service.method(PROP, in_signature='s', out_signature='a{sv}')
    def GetAll(self, iface):
        """GetAll 은 D-Bus Properties.GetAll 요청에 특성 속성을 돌려줍니다.

        다른 인터페이스 질의는 ValueError 로 거절한다.
        """
        if iface != GATT_CHR:
            raise ValueError(iface)
        return self.props()[GATT_CHR]

    @dbus.service.method(GATT_CHR, in_signature='a{sv}', out_signature='ay')
    def ReadValue(self, options):
        """ReadValue 는 호스트의 읽기 요청에 offset 부터의 현재 값을 돌려줍니다.

        Report Map 처럼 MTU 보다 긴 값은 호스트가 offset 을 늘려 나눠 읽으므로 offset 을 지켜야 한다.
        offset 이 길이보다 크면 BlueZ 규약대로 InvalidOffset 을 낸다.
        """
        offset = int(options.get('offset', 0))
        if offset > len(self.value):
            raise dbus.exceptions.DBusException('Invalid offset', name='org.bluez.Error.InvalidOffset')
        return barray(self.value[offset:])

    @dbus.service.method(GATT_CHR, in_signature='aya{sv}', out_signature='')
    def WriteValue(self, val, options):
        """WriteValue 는 호스트의 쓰기를 콜백에 넘긴 뒤 값을 바꿉니다.

        콜백(예: set_mode)이 예외로 거절하면 값을 바꾸지 않도록 콜백을 먼저 부른다.
        콜백이 없는 특성은 읽기 전용이므로 NotPermitted 로 거절한다.
        """
        if self.onwrite is None:
            raise dbus.exceptions.DBusException('Read-only', name='org.bluez.Error.NotPermitted')
        new_value = bytes(val)
        self.onwrite(new_value)
        self.value = new_value

    @dbus.service.method(GATT_CHR, in_signature='', out_signature='')
    def StartNotify(self):
        """StartNotify 는 호스트가 이 특성의 notify 를 구독했음을 기록합니다.

        구독 전에 보낸 보고는 호스트에 닿지 않으므로 send 가 이 플래그로 전송 여부를 판단한다.
        """
        self.notifying = True
        print(f'Host subscribed: {self.uuid}  ({self.path})', flush=True)

    @dbus.service.method(GATT_CHR, in_signature='', out_signature='')
    def StopNotify(self):
        """StopNotify 는 호스트의 notify 구독 해제를 기록합니다.

        해제 뒤 send 가 False 를 돌려줘 엔진이 "구독 안 됨" 오류로 시퀀스를 멈추게 한다.
        """
        self.notifying = False
        print(f'Host unsubscribed: {self.uuid}', flush=True)

    @dbus.service.signal(PROP, signature='sa{sv}as')
    def PropertiesChanged(self, interface, changed, invalidated):
        """PropertiesChanged 는 D-Bus 속성 변경 신호를 내보냅니다.

        BlueZ 는 Value 의 PropertiesChanged 신호를 GATT notification 으로 바꿔 호스트에 보낸다.
        본문은 비어 있고 데코레이터가 신호 전송을 맡는다.
        """
        pass

    def send(self, value):
        """send 는 값을 바꾸고, 구독 중이면 notify 를 내보낸 뒤 True 를 돌려줍니다.

        반환값은 "BlueZ 에 넘겼다"는 뜻일 뿐 호스트(Windows·게임)가 처리했다는 확인이 아니다.
        GLib 메인 루프 스레드에서만 불러야 한다(_run_glib 경유).
        """
        self.value = bytes(value)
        if self.notifying:
            self.PropertiesChanged(GATT_CHR, {'Value': barray(self.value)}, [])
            return True
        return False


class Descriptor(dbus.service.Object):
    """Descriptor 는 특성에 딸린 읽기 전용 GATT 디스크립터입니다.

    HOGP 에서는 주로 Report Reference(0x2908: Report ID, 종류 1=입력·2=출력)를 담는다.
    """
    def __init__(self, bus, characteristic, index, uuid, value, flags):
        """__init__ 은 부모 특성 아래 경로와 값·flag 를 저장합니다.

        경로를 부모 특성 경로 밑에 둬야 BlueZ 가 소속을 올바로 묶는다.
        """
        self.path = f'{characteristic.path}/desc{index}'
        super().__init__(bus, self.path)
        self.ch = characteristic
        self.uuid = iid(uuid)
        self.value = bytes(value)
        self.flags = flags

    def props(self):
        """props 는 GattDescriptor1 속성 사전을 돌려줍니다.

        GetManagedObjects 와 GetAll 이 같은 내용을 내도록 한 곳에서 만든다.
        """
        return {GATT_DESC: {
            'Characteristic': dbus.ObjectPath(self.ch.path),
            'UUID': dbus.String(self.uuid),
            'Flags': dbus.Array(self.flags, signature='s'),
        }}

    @dbus.service.method(PROP, in_signature='s', out_signature='a{sv}')
    def GetAll(self, iface):
        """GetAll 은 D-Bus Properties.GetAll 요청에 디스크립터 속성을 돌려줍니다.

        다른 인터페이스 질의는 ValueError 로 거절한다.
        """
        if iface != GATT_DESC:
            raise ValueError(iface)
        return self.props()[GATT_DESC]

    @dbus.service.method(GATT_DESC, in_signature='a{sv}', out_signature='ay')
    def ReadValue(self, options):
        """ReadValue 는 offset 부터의 디스크립터 값을 돌려줍니다.

        값이 짧아 offset 검사를 하지 않는다(범위를 넘으면 빈 배열이 나간다).
        """
        offset = int(options.get('offset', 0))
        return barray(self.value[offset:])


class Advertisement(dbus.service.Object):
    """Advertisement 는 HID 장치로 보이게 하는 LE 광고 객체입니다.

    Windows 가 장치 검색에서 키보드/마우스로 보여 주려면 HID 서비스 UUID(0x1812)와 Appearance 를 광고해야 한다.
    """
    path = f'{ROOT}/advertisement0'

    def __init__(self, bus, device_name):
        """__init__ 은 광고 경로에 객체를 내보내고 광고 이름을 저장합니다.

        이전에 페어링한 이름과 같아야 Windows 쪽 기존 장치로 다시 붙는다.
        """
        super().__init__(bus, self.path)
        self.device_name = device_name

    @dbus.service.method(PROP, in_signature='s', out_signature='a{sv}')
    def GetAll(self, iface):
        """GetAll 은 BlueZ 가 읽어 가는 광고 내용을 돌려줍니다.

        Appearance 0x03C0 은 일반 HID 장치 값이다. Discoverable 로 페어링 전에도 검색되게 한다.
        """
        if iface != ADV:
            raise ValueError(iface)
        return {
            'Type': 'peripheral',
            'ServiceUUIDs': dbus.Array(['1812'], signature='s'),
            'LocalName': dbus.String(self.device_name),
            'Appearance': dbus.UInt16(0x03C0),
            'Discoverable': dbus.Boolean(True),
        }

    @dbus.service.method(ADV, in_signature='', out_signature='')
    def Release(self):
        """Release 는 BlueZ 가 광고를 해제했을 때 불립니다.

        어댑터 재시작 등으로 광고가 끊긴 사실을 로그로 남기기 위한 것이다(재등록은 하지 않는다).
        """
        print('LE advertisement released by BlueZ', flush=True)


class PairingAgent(dbus.service.Object):
    """PairingAgent 는 페어링 중 PIN·passkey 를 콘솔에 보여 주는 BlueZ 에이전트입니다.

    Pi 에는 입력 장치가 없으므로 DisplayOnly 로 등록하고, 표시만 한 채 요청을 모두 받아들인다.
    프로토타입용이라 확인 요청을 Pi 쪽에서 자동 수락한다(자기 PC 만 페어링해야 한다).
    """
    path = f'{ROOT}/agent'

    def __init__(self, bus):
        """__init__ 은 에이전트 경로에 객체를 내보냅니다.

        RegisterAgent 가 이 경로를 참조하므로 등록 전에 내보내져 있어야 한다.
        """
        super().__init__(bus, self.path)

    @dbus.service.method(AGENT, in_signature='', out_signature='')
    def Release(self):
        """Release 는 BlueZ 가 에이전트를 해제할 때 불립니다.

        해제 사실만 로그로 남긴다.
        """
        print('Pairing agent released', flush=True)

    @dbus.service.method(AGENT, in_signature='', out_signature='')
    def Cancel(self):
        """Cancel 은 진행 중인 페어링 요청이 취소될 때 불립니다.

        취소 사실만 로그로 남긴다.
        """
        print('Pairing cancelled', flush=True)

    @dbus.service.method(AGENT, in_signature='o', out_signature='')
    def RequestAuthorization(self, device):
        """RequestAuthorization 은 페어링 허가 요청을 로그만 남기고 허가합니다.

        예외 없이 반환하면 BlueZ 는 허가로 본다.
        """
        print(f'Pairing authorization requested: {device}', flush=True)

    @dbus.service.method(AGENT, in_signature='os', out_signature='')
    def DisplayPinCode(self, device, pincode):
        """DisplayPinCode 는 Windows 에 입력할 PIN 을 콘솔에 보여 줍니다.

        Pi 에 화면 입력 수단이 없어 사용자가 콘솔 값을 보고 Windows 에 입력해야 한다.
        """
        print(f'\n[PAIRING] Device {device}: PIN = {pincode}', flush=True)
        print('[PAIRING] If Windows asks for this PIN, enter it in Windows.', flush=True)

    @dbus.service.method(AGENT, in_signature='ouq', out_signature='')
    def DisplayPasskey(self, device, passkey, entered):
        """DisplayPasskey 는 6자리 passkey 를 콘솔에 보여 줍니다.

        entered 는 상대가 이미 입력한 자릿수라 0 일 때(처음 알릴 때)만 출력해 같은 값을 되풀이하지 않는다.
        """
        if int(entered) == 0:
            print(f'\n[PAIRING] Device {device}: PASSKEY = {int(passkey):06d}', flush=True)
            print('[PAIRING] If Windows asks for this code, enter it in Windows.', flush=True)

    @dbus.service.method(AGENT, in_signature='ou', out_signature='')
    def RequestConfirmation(self, device, passkey):
        """RequestConfirmation 은 숫자 비교 확인을 출력하고 Pi 쪽에서 수락합니다.

        예외 없이 반환하므로 자동 수락이다. 프로토타입 편의를 위한 것이고, 주변의 다른 PC 도
        같은 방식으로 붙을 수 있으니 자기 PC 만 페어링해야 한다.
        """
        print(f'\n[PAIRING] Confirm number on Windows matches Pi: {int(passkey):06d}', flush=True)
        print('[PAIRING] Prototype: confirmation is accepted on Pi side; only pair your own PC.', flush=True)

    @dbus.service.method(AGENT, in_signature='os', out_signature='')
    def AuthorizeService(self, device, uuid):
        """AuthorizeService 는 서비스 접근 허가 요청을 로그만 남기고 허가합니다.

        예외 없이 반환하면 BlueZ 는 허가로 본다.
        """
        print(f'Service authorization: {device}, UUID={uuid}', flush=True)


class PiHID:
    """PiHID 는 HOGP 에 필요한 GATT 서비스(HID·장치 정보·배터리)를 만들고 보고를 보냅니다.

    Windows 는 HID 서비스만이 아니라 DIS(PnP ID)와 Battery 서비스도 있어야 HOGP 장치로 인식하므로 함께 둔다.
    protocol_mode 가 report(1)일 때와 boot(0)일 때 쓰는 특성이 다르므로 여기서 선택한다.
    모든 메서드는 GLib 메인 루프 스레드에서 불린다.
    """
    def __init__(self, bus):
        """__init__ 은 세 서비스와 모든 특성·디스크립터를 만들어 Application 에 붙입니다.

        RegisterApplication 전에 트리가 완성돼 있어야 BlueZ 가 한 번에 읽어 간다.
        """
        self.app = Application(bus)
        hid = Service(bus, 0, '1812')
        self.app.services.append(hid)

        # 보안 flag(encrypt-*)는 HOGP 접근에 LE 링크 암호화를 요구한다.
        # HID Information(0x2A4A): bcdHID 0x0111(리틀엔디언 11 01), 국가 코드 0, flags 0x02(normally connectable).
        self.info = hid.add(bus, '2a4a', ['encrypt-read'], bytes([0x11,0x01,0x00,0x02]))
        self.map = hid.add(bus, '2a4b', ['encrypt-read'], REPORT_MAP)
        # Protocol Mode(0x2A4E): 1=report, 0=boot. bytearray 로 두어 set_mode 가 제자리에서 바꾼다.
        self.protocol_mode = bytearray([1])
        self.mode = hid.add(bus, '2a4e', ['encrypt-read','encrypt-write','write-without-response'],
                            b'\x01', self.set_mode)
        # HID Control Point(0x2A4C): suspend/exit suspend 를 받지만 처리할 일이 없어 무시한다.
        self.control = hid.add(bus, '2a4c', ['write-without-response','encrypt-write'], b'', lambda v: None)
        # Report(0x2A4D) 특성들. Report Reference 디스크립터 [Report ID, 종류(1=입력, 2=출력)].
        self.kb = hid.add(bus, '2a4d', ['encrypt-read','notify','encrypt-notify'], bytes(8))
        self.kb.add_desc(bus, '2908', bytes([1,1]), ('encrypt-read',))
        self.mouse = hid.add(bus, '2a4d', ['encrypt-read','notify','encrypt-notify'], bytes(4))
        self.mouse.add_desc(bus, '2908', bytes([2,1]), ('encrypt-read',))
        # 새 절대 X/Y 마우스(Report ID 3). 상대 마우스와 분리된 컬렉션이다.
        self.abs_mouse = hid.add(bus, '2a4d',
                                 ['encrypt-read','notify','encrypt-notify'], bytes(5))
        self.abs_mouse.add_desc(bus, '2908', bytes([3,1]), ('encrypt-read',))
        # 키보드 LED 출력 보고(Report ID 1, 종류 2=출력). 호스트가 Caps Lock 등 상태를 써 넣는다.
        self.led = hid.add(bus, '2a4d', ['encrypt-read','encrypt-write','write','write-without-response'],
                           bytes(1), self.set_led)
        self.led.add_desc(bus, '2908', bytes([1,2]), ('encrypt-read',))
        # 부트 프로토콜 특성(Boot Keyboard Input 0x2A22, Boot Mouse Input 0x2A33, Boot Keyboard Output 0x2A32).
        # BIOS 처럼 Report Map 을 해석하지 않는 호스트가 boot 모드로 바꿀 때 쓰인다.
        self.boot_kb = hid.add(bus, '2a22', ['encrypt-read','notify','encrypt-notify'], bytes(8))
        self.boot_mouse = hid.add(bus, '2a33', ['encrypt-read','notify','encrypt-notify'], bytes(3))
        self.boot_led = hid.add(bus, '2a32', ['encrypt-write','write','write-without-response'],
                                bytes(1), self.set_led)

        dis = Service(bus, 1, '180a')
        self.app.services.append(dis)
        # 실험용 PnP ID 일 뿐이다. 제품에는 정식으로 할당받은 식별자로 바꿔야 한다.
        # 형식: Vendor ID Source(0x02=USB-IF), VID 0x1D6B, PID 0x0001, 버전 0x0001(모두 리틀엔디언).
        dis.add(bus, '2a50', ['encrypt-read'], bytes([0x02,0x6b,0x1d,0x01,0x00,0x01,0x00]))

        battery = Service(bus, 2, '180f')
        self.app.services.append(battery)
        # 전원 연결형 프로토타입: HOGP 탐색을 위해 고정값 100% 를 노출한다.
        battery.add(bus, '2a19', ['encrypt-read'], bytes([100]))

    def set_mode(self, data):
        """set_mode 는 호스트가 쓴 Protocol Mode(0=boot, 1=report)를 적용합니다.

        모드가 바뀌면 이후 보고가 다른 특성으로 가므로, 이전 모드에서 눌린 채로 남은 키·버튼을
        먼저 떼지 않으면 호스트에서 입력이 눌린 상태로 남는다.
        잘못된 값은 ValueError 로 거절해 WriteValue 가 값을 바꾸지 않게 한다.
        """
        if len(data) != 1 or data[0] not in (0, 1):
            raise ValueError('bad protocol mode')
        if data[0] != self.protocol_mode[0]:
            # 아직 protocol_mode 를 바꾸기 전이라 active_keyboard 는 이전 모드의 키보드다.
            keyboard = self.active_keyboard
            if any(keyboard.value):
                keyboard.send(bytes(8))
            # 절대 마우스는 report 모드에만 있으므로 report→boot 로 갈 때 버튼만 떼고 좌표는 유지한다.
            if self.protocol_mode[0] == 1 and self.abs_mouse.value[0]:
                self.abs_mouse.send(b'\0' + self.abs_mouse.value[1:])
        self.protocol_mode[:] = data
        print('Protocol mode:', 'boot' if data[0] == 0 else 'report', flush=True)

    def set_led(self, data):
        """set_led 는 호스트가 보낸 키보드 LED 상태를 로그로 남깁니다.

        LED 를 실제로 켤 장치가 없지만, 쓰기를 받아들여야 호스트가 오류로 보지 않는다.
        """
        if data:
            print(f'Keyboard LED state: {data[0]:02x}', flush=True)

    def send_kb(self, report):
        """send_kb 는 8바이트 키보드 보고를 현재 프로토콜의 키보드 특성으로 보냅니다.

        report/boot 키보드 보고 형식이 같아 그대로 보내면 된다. 반환값은 구독 여부(Characteristic.send).
        """
        return self.active_keyboard.send(report)

    @property
    def active_keyboard(self):
        """active_keyboard 는 현재 프로토콜 모드에서 쓰는 키보드 입력 특성입니다.

        boot 모드에서 Report ID 1 특성으로 보내면 호스트가 받지 않으므로 모드로 고른다.
        """
        return self.kb if self.protocol_mode[0] == 1 else self.boot_kb

    def send_mouse(self, report):
        """send_mouse 는 상대 마우스 보고를 현재 프로토콜에 맞게 보냅니다.

        boot 마우스는 3바이트(버튼·X·Y)라 휠 바이트를 잘라 보낸다.
        """
        if self.protocol_mode[0] == 1:
            return self.mouse.send(report)
        return self.boot_mouse.send(report[:3])

    def send_absolute_mouse(self, report):
        """send_absolute_mouse 는 5바이트 절대 마우스 보고를 보냅니다.

        boot 모드에는 절대 마우스가 없으므로 False 를 돌려 엔진이 "구독 안 됨" 오류로 멈추게 한다.
        """
        return self.protocol_mode[0] == 1 and self.abs_mouse.send(report)

    def subscribed(self):
        """subscribed 는 각 입력 특성의 notify 구독 여부와 프로토콜 모드를 사전으로 돌려줍니다.

        호스트가 구독하지 않은 채널로 보내면 입력이 사라지므로, 상태 화면에서 이를 보여 주려고 존재한다.
        """
        return {'keyboard': self.active_keyboard.notifying, 'boot_keyboard': self.boot_kb.notifying,
                'mouse': self.mouse.notifying, 'boot_mouse': self.boot_mouse.notifying,
                'absolute_mouse': self.protocol_mode[0] == 1 and self.abs_mouse.notifying,
                'protocol_mode': 'report' if self.protocol_mode[0] == 1 else 'boot'}



class BleHidController:
    """BleHidController 는 BLE HID 서비스의 수명을 관리하고 *시퀀스 단위* 입력 API 만 내놓습니다.

    단일 동작 API 를 두지 않은 것은, 모든 입력을 HidSequenceEngine 의 전체 검증·해제 보장을 거치게 하려는 것이다.
    BlueZ D-Bus 객체는 GLib 메인 루프 스레드('BLE-HID-GLib')에서만 다루고, 시퀀스는 별도 스레드에서
    실행하며 보고 전송만 _run_glib 으로 GLib 스레드에 넘긴다. 동시에 한 시퀀스만 실행한다.

    Args:
      screen_width/height: Windows 주 모니터의 물리 픽셀 크기.
      device_name: 이전에 페어링한 v5 와 같은 광고 이름을 쓴다.
      adapter: BlueZ 어댑터, 보통 hci0.
      require_wait: 두 HID 동작 사이마다 명시적 wait 를 요구한다.
    """
    def __init__(self, screen_width: int, screen_height: int, *,
                 device_name: str = 'Pi5-ABS-HID', adapter: str = 'hci0',
                 key_pulse_ms: int = KEY_PULSE_MS, require_wait: bool = True):
        """__init__ 은 상태 이벤트·락과 시퀀스 엔진을 만듭니다(BLE 는 start 에서 시작).

        엔진의 전송 함수를 GLib 디스패치 래퍼로 주입해, 엔진이 BlueZ·스레드를 몰라도 되게 한다.
        _stopped·_end_of_sequence 는 "멈춤·실행 중인 시퀀스 없음" 상태에서 시작하므로 처음부터 set 해 둔다.
        """
        self.screen_width=screen_width
        self.screen_height=screen_height
        self.device_name=device_name
        self.adapter=adapter
        self._ready=threading.Event()
        self._stopped=threading.Event()
        self._stopped.set()
        self._end_of_sequence=threading.Event()
        self._end_of_sequence.set()
        self._sequence_lock = threading.Lock()
        self._active_cancel = None
        self._stopping=False
        self._start_error: Exception | None=None
        self._run_thread: threading.Thread | None=None
        self._loop=None
        self._hid=None
        self._running=False
        self._engine=HidSequenceEngine(
            screen_width,screen_height,send_keyboard=self._send_keyboard,
            send_absolute_mouse=self._send_absolute,
            key_pulse_ms=key_pulse_ms, require_wait=require_wait)

    def _run_glib(self, callback: Callable[[],Any], timeout: float=3.0) -> Any:
        """_run_glib 은 callback 을 GLib 메인 루프 스레드에서 실행하고 결과를 기다려 돌려줍니다.

        dbus-python 객체는 메인 루프 스레드 밖에서 신호를 내면 안전하지 않으므로 idle_add 로 넘긴다.
        timeout 초(기본 3) 안에 끝나지 않으면 TimeoutError. 아직 시작 전이면 취소해 "보내지 않음"을,
        이미 실행 중이었다면 "전달 여부 모름"을 구분해 알린다.
        """
        if not self._running or self._loop is None:
            raise RuntimeError('BLE HID service not running')
        pending = Future()
        def invoke():
            # 호출자가 시간 초과로 이미 cancel 했다면 실행하지 않는다.
            if pending.set_running_or_notify_cancel():
                try:
                    pending.set_result(callback())
                except BaseException as error:
                    pending.set_exception(error)
            # False 를 돌려야 GLib idle 소스가 한 번만 실행되고 제거된다.
            return False
        GLib.idle_add(invoke)
        try:
            return pending.result(timeout)
        # 주의: Python 3.10 에서는 concurrent.futures.TimeoutError 가 내장 TimeoutError 와 다른 클래스라
        # 이 except 에 걸리지 않는다(3.11 부터 같은 클래스). README 는 3.10 이상을 요구한다.
        except TimeoutError:
            if pending.done():
                return pending.result()
            if pending.cancel():
                raise TimeoutError('GLib dispatch timed out before report was sent') from None
            raise TimeoutError('GLib dispatch timed out during report; delivery unknown') from None

    def _send_keyboard(self, report: bytes) -> bool:
        """_send_keyboard 는 엔진의 키보드 보고를 GLib 스레드에서 보냅니다.

        엔진이 받는 전송 함수 형태(bytes → bool)에 맞추기 위한 어댑터다.
        """
        return bool(self._run_glib(lambda: self._hid.send_kb(report)))

    def _send_absolute(self, report: bytes) -> bool:
        """_send_absolute 는 엔진의 절대 마우스 보고를 GLib 스레드에서 보냅니다.

        엔진이 받는 전송 함수 형태(bytes → bool)에 맞추기 위한 어댑터다.
        """
        return bool(self._run_glib(lambda: self._hid.send_absolute_mouse(report)))

    def _ble_thread(self):
        """_ble_thread 는 BlueZ 등록부터 GLib 메인 루프 실행, 종료 정리까지 맡는 스레드 본문입니다.

        D-Bus 객체 생성·등록·해제를 모두 같은 스레드에서 해야 dbus-python 이 안전하므로 한 함수에 모았다.
        어댑터 속성(Powered·Pairable·Discoverable·Alias)은 원래 값을 저장했다가 끝날 때 되돌린다.
        등록에 성공한 것만 해제하도록 registered 로 단계를 기록한다.
        """
        registered={'agent':False,'gatt':False,'adv':False}
        original={}
        prop=None
        gatt_mgr=None
        adv_mgr=None
        agent_mgr=None
        advert=None
        agent=None
        try:
            # D-Bus 비동기 응답(reply_handler)을 GLib 루프로 받으려면 기본 메인 루프를 먼저 정해야 한다.
            dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
            bus=dbus.SystemBus()
            path=f'/org/bluez/{self.adapter}'
            adapter_obj=bus.get_object(BLUEZ,path)
            prop=dbus.Interface(adapter_obj,PROP)
            gatt_mgr=dbus.Interface(adapter_obj,GATT_MANAGER)
            adv_mgr=dbus.Interface(adapter_obj,ADV_MANAGER)
            agent_mgr=dbus.Interface(bus.get_object(BLUEZ,'/org/bluez'),AGENT_MANAGER)
            self._hid=PiHID(bus)
            advert=Advertisement(bus,self.device_name)
            agent=PairingAgent(bus)
            self._loop=GLib.MainLoop()
            for key,new_value in (('Powered',True),('Pairable',True),('Discoverable',True),
                                  ('Alias',self.device_name)):
                original[key]=prop.Get('org.bluez.Adapter1',key)
                new_val=(dbus.String(new_value) if key=='Alias' else dbus.Boolean(new_value))
                prop.Set('org.bluez.Adapter1',key,new_val)
            agent_mgr.RegisterAgent(dbus.ObjectPath(agent.path),'DisplayOnly')
            registered['agent']=True
            print('[BLE] Pairing agent: DisplayOnly',flush=True)
            agent_mgr.RequestDefaultAgent(dbus.ObjectPath(agent.path))

            def fail(label, err):
                # 비동기 등록 실패: start() 가 깨어나 오류를 보도록 ready 를 set 하고 루프를 끝낸다.
                self._start_error=RuntimeError(f'{label}: {err}')
                print(f'[BLE ERROR] {label}: {err}',flush=True)
                self._ready.set()
                GLib.idle_add(self._loop.quit)

            def adv_ok():
                # 광고까지 성공해야 "실행 중" 이다. 그 전에는 _run_glib 이 거절한다.
                registered['adv']=True
                self._running=True
                print(f'[BLE] Advertising started: {self.device_name}',flush=True)
                self._ready.set()

            def app_ok():
                # GATT 등록 성공 뒤에 광고를 등록한다(서비스가 없는 광고가 먼저 보이지 않게).
                registered['gatt']=True
                print('[BLE] GATT HID service registered',flush=True)
                adv_mgr.RegisterAdvertisement(dbus.ObjectPath(advert.path),{},
                    reply_handler=adv_ok, error_handler=lambda e:fail('Advertisement',e))

            # RegisterApplication 처리 중 BlueZ 가 우리 GetManagedObjects 를 되부르므로,
            # 루프를 돌리기 전 동기 호출하면 응답할 수 없어 비동기(reply_handler)로 부른다(BlueZ 예제와 같은 방식).
            gatt_mgr.RegisterApplication(dbus.ObjectPath(ROOT),{},
                reply_handler=app_ok,error_handler=lambda e:fail('GATT registration',e))
            self._loop.run()
        except Exception as e:
            self._start_error=e
            print(f'[BLE ERROR] {type(e).__name__}: {e}',flush=True)
            self._ready.set()
        finally:
            # 먼저 _running 을 내려 새 전송을 막고, 실행 중인 시퀀스를 취소한다.
            self._running=False
            self.cancel_sequence()
            print('[BLE] Stopping HID service...',flush=True)
            # 등록의 역순(광고 → GATT → 에이전트)으로 해제하고, 정리 실패는 로그만 남기고 계속한다.
            if registered['adv']:
                try:adv_mgr.UnregisterAdvertisement(dbus.ObjectPath(advert.path))
                except Exception as e:print('[BLE ERROR] advertisement cleanup:',e,flush=True)
            if registered['gatt']:
                try:gatt_mgr.UnregisterApplication(dbus.ObjectPath(ROOT))
                except Exception as e:print('[BLE ERROR] GATT cleanup:',e,flush=True)
            if registered['agent']:
                try:agent_mgr.UnregisterAgent(dbus.ObjectPath(agent.path))
                except Exception as e:print('[BLE ERROR] agent cleanup:',e,flush=True)
            if prop is not None:
                for key,value in original.items():
                    try:prop.Set('org.bluez.Adapter1',key,value)
                    except Exception as e:print('[BLE ERROR] restore',key,e,flush=True)
            self._loop=None
            self._hid=None
            self._ready.set()
            self._stopped.set()
            print('[BLE] Service stopped',flush=True)

    def start(self, timeout: float = 20.0) -> None:
        """start 는 GATT·광고를 등록하고 BlueZ 이벤트 루프 스레드를 시작합니다.

        등록은 비동기로 끝나므로 광고 성공(또는 실패)까지 _ready 로 기다려야 호출자가 바로 시퀀스를 보낼 수 있다.
        timeout 초(기본 20) 안에 끝나지 않으면 stop 후 TimeoutError, 등록 실패면 RuntimeError.
        """
        if self._run_thread is not None and self._run_thread.is_alive():
            raise RuntimeError('BLE HID already started')
        self._ready.clear()
        self._stopped.clear()
        self._stopping=False
        self._start_error=None
        self._run_thread=threading.Thread(target=self._ble_thread,name='BLE-HID-GLib',daemon=True)
        self._run_thread.start()
        if not self._ready.wait(timeout):
            self.stop()
            raise TimeoutError('BLE HID advertisement registration timed out')
        if self._start_error is not None:
            raise RuntimeError('BLE HID startup failed') from self._start_error
        if not self._running:
            raise RuntimeError('BLE HID stopped during startup')

    def status(self) -> dict[str,Any]:
        """status 는 로컬 notify 구독 플래그의 스냅숏을 돌려줍니다.

        구독은 Windows 가 보고를 받을 준비가 됐다는 뜻일 뿐, 게임이 입력을 처리했다는 증거가 아니다.
        실행 중이 아니면 GLib 스레드를 부르지 않고 모두 False 를 돌려준다.
        """
        if not self._running:
            return {'running':False,'keyboard':False,'absolute_mouse':False,
                    'mouse':False,'boot_keyboard':False,'boot_mouse':False}
        return {'running':True, **self._run_glib(self._hid.subscribed)}

    def _reserve_sequence(self):
        """_reserve_sequence 는 실행 슬롯을 차지하고 그 시퀀스의 취소 이벤트를 돌려줍니다.

        스레드를 띄우기 전에 슬롯을 잡아야 두 시퀀스가 동시에 시작되는 경합을 막을 수 있다.
        이미 실행 중이면 None 을 돌려주고, _execute 가 이를 'busy' 결과로 바꾼다.
        """
        with self._sequence_lock:
            if self._active_cancel is not None:
                return None
            self._active_cancel = threading.Event()
            self._end_of_sequence.clear()
            return self._active_cancel

    def _release_sequence(self):
        """_release_sequence 는 실행 슬롯을 비우고 종료 대기자를 깨웁니다.

        stop 이 _end_of_sequence 로 실행 중 시퀀스의 해제 보고가 끝나기를 기다리므로 반드시 불려야 한다.
        """
        with self._sequence_lock:
            self._active_cancel = None
            self._end_of_sequence.set()

    def _execute(self, sequence: list[dict[str,Any]], seed: int | None, cancellation,
                 *, jitter: bool = True) -> SequenceResult:
        """_execute 는 예약된 슬롯으로 엔진을 돌리고 결과를 돌려줍니다(호출 스레드에서 블록).

        슬롯 해제를 finally 에 둬 예외가 나도 다음 시퀀스가 영원히 busy 가 되지 않게 한다.
        cancellation 이 None 이면 슬롯을 얻지 못한 것이므로 해제하지 않고 'busy' 를 돌려준다.
        """
        total=len(sequence) if isinstance(sequence,list) else 0
        if cancellation is None:
            return SequenceResult('busy',total,seed=seed,
                                  error='another sequence is running')
        try:
            if not self._running or self._stopping:
                return SequenceResult('failed',total,seed=seed,
                                      error='BLE HID not started or shutting down')
            result=self._engine.run(sequence,seed=seed,jitter=jitter,cancel_event=cancellation)
            if not result.ok:
                print(f'[HID ERROR] sequence {result.status}: {result.error}',flush=True)
            if result.release_errors:
                print(f'[BLE ERROR] release reports: {result.release_errors}', flush=True)
            return result
        finally:
            self._release_sequence()

    def execute_sequence(self, sequence: list[dict[str,Any]]) -> SequenceResult:
        """execute_sequence 는 시퀀스를 호출 스레드에서 끝까지 실행합니다(블록).

        단일 동작 공개 API 는 없다. 지연 흔들림(jitter)을 항상 켜고 현재 시각(ns)을 seed 로 쓴다.
        """
        return self._execute(sequence,time.time_ns(),self._reserve_sequence())

    def submit_sequence(self, sequence: list[dict[str,Any]],
                        on_complete: Callable[[SequenceResult],None] | None=None, *, jitter: bool = True) -> Future:
        """submit_sequence 는 시퀀스를 새 스레드에서 실행하고 Future[SequenceResult] 를 바로 돌려줍니다.

        UI 스레드가 입력 완료를 기다리며 멈추지 않게 하려는 비동기 API 다.
        on_complete 는 시퀀스 스레드('BLE-HID-sequence')에서 불리므로 UI 갱신은 호출자가 UI 스레드로 넘겨야 한다.
        jitter=False 면 seed 없이 고정 지연으로 실행한다(측정용).
        """
        seed=time.time_ns() if jitter else None
        future=Future()
        # 슬롯은 스레드를 띄우기 전에 잡는다. 실패(None)해도 스레드 안에서 'busy' 결과로 끝난다.
        cancellation = self._reserve_sequence()
        def runner():
            # Future 가 시작 전에 취소됐으면 잡아 둔 슬롯만 돌려주고 끝낸다.
            if not future.set_running_or_notify_cancel():
                if cancellation is not None:
                    self._release_sequence()
                return
            try:
                value=self._execute(sequence,seed,cancellation,jitter=jitter)
                future.set_result(value)
                if on_complete is not None:
                    # 콜백 오류가 Future 결과를 덮어쓰지 않도록 따로 잡는다.
                    try:on_complete(value)
                    except Exception as e:print('[HID ERROR] completion callback:',e,flush=True)
            except BaseException as e:
                future.set_exception(e)
        try:
            threading.Thread(target=runner,name='BLE-HID-sequence',daemon=True).start()
        except RuntimeError:
            # 스레드를 만들 수 없으면(인터프리터 종료 중 등) 잡아 둔 슬롯을 돌려준다.
            if cancellation is not None:
                self._release_sequence()
            raise
        return future

    def cancel_sequence(self) -> None:
        """cancel_sequence 는 실행 중인 시퀀스에 취소를 알립니다.

        엔진은 다음 대기·단계 경계에서 멈추고, 이어서 눌린 입력의 해제를 최선을 다해 시도한다.
        실행 중인 시퀀스가 없으면 아무 일도 하지 않는다.
        """
        with self._sequence_lock:
            if self._active_cancel is not None:
                self._active_cancel.set()

    def stop(self, timeout: float = 8.0) -> None:
        """stop 은 시퀀스를 멈추고 BlueZ 서비스를 내립니다. 아직 구독 중이면 입력을 떼는 보고를 보냅니다.

        GATT 를 먼저 해제하면 호스트에 키가 눌린 채로 남을 수 있어, 중립 보고를 보낸 뒤 루프를 끝낸다.
        시퀀스 종료는 최대 min(timeout, 4)초, 스레드 종료는 최대 timeout 초 기다린다.
        """
        self._stopping=True
        self.cancel_sequence()
        self._end_of_sequence.wait(timeout=min(timeout,4.0))
        if self._running:
            try:
                # GATT 를 해제하기 전에 중립 보고를 보낸다.
                # 종료 때 절대 좌표 0 보고는 절대 보내지 않는다: 커서가 화면 왼쪽 위로 튄다.
                self._run_glib(lambda: self._hid.send_kb(bytes(8)))
            except Exception as e:print('[BLE ERROR] neutral report:',e,flush=True)
        if self._loop is not None:
            GLib.idle_add(self._loop.quit)
        if self._run_thread is not None and self._run_thread.is_alive():
            self._run_thread.join(timeout=timeout)
        if self._run_thread is not None and self._run_thread.is_alive():
            print('[BLE ERROR] GLib worker still alive after stop timeout',flush=True)

    def __enter__(self):
        """__enter__ 는 with 블록 진입 시 서비스를 시작합니다.

        with 블록으로 쓰면 예외가 나도 __exit__ 에서 stop 이 보장된다.
        """
        self.start()
        return self

    def __exit__(self,exc_type,exc,tb):
        """__exit__ 는 with 블록을 나갈 때 서비스를 멈춥니다.

        False 를 돌려 블록 안 예외를 삼키지 않는다.
        """
        self.stop()
        return False
