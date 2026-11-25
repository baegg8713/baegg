#!/usr/bin/env python3
"""Legacy Raspberry Pi 5 BLE HOGP reference. The integrated app uses native/pi_hid.

Public class: BleHidController.
No CLI, HTTP server or graphical frontend is started by this module.
Requires Raspberry Pi OS, BlueZ, dbus-python, gi; run with permissions for system D-Bus.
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
    return dbus.Array([dbus.Byte(x) for x in value], signature='y')


def iid(hex_string):
    """Convert a short Bluetooth SIG UUID to its full UUID."""
    return f'0000{hex_string.lower()}-0000-1000-8000-00805f9b34fb'


# One HID service with keyboard and TWO mouse top-level collections:
# Report ID 1: keyboard, 8 bytes (HOGP Report value excludes Report ID)
# Report ID 2: existing relative mouse, 4 bytes
# Report ID 3: absolute mouse, 5 bytes (buttons + X uint16 + Y uint16)
# Windows HID/GATT recognition of an absolute mouse must be tested on hardware.
# A Windows GATT cache reset/re-pair is needed after changing Report Map.
KEYBOARD_REPORT_MAP = bytes.fromhex('''
05 01 09 06 A1 01 85 01
05 07 19 E0 29 E7 15 00 25 01 75 01 95 08 81 02
95 01 75 08 81 01
95 05 75 01 05 08 19 01 29 05 91 02
95 01 75 03 91 01
95 06 75 08 15 00 25 65 05 07 19 00 29 65 81 00
C0
''')
MOUSE_REPORT_MAP = bytes.fromhex('''
05 01 09 02 A1 01 85 02
09 01 A1 00
05 09 19 01 29 03 15 00 25 01 95 03 75 01 81 02
95 01 75 05 81 01
05 01 09 30 09 31 09 38 15 81 25 7F 75 08 95 03 81 06
C0 C0
''')
# Extra, independent mouse collection: two 16-bit ABSOLUTE axes (0..32767).
# Application Mouse / Physical Pointer / 3 buttons / X,Y absolute.
ABS_MOUSE_REPORT_MAP = bytes.fromhex('''
05 01 09 02 A1 01 85 03
09 01 A1 00
05 09 19 01 29 03 15 00 25 01 95 03 75 01 81 02
95 01 75 05 81 03
05 01 09 30 09 31 15 00 26 FF 7F 75 10 95 02 81 02
C0 C0
''')
REPORT_MAP = KEYBOARD_REPORT_MAP + MOUSE_REPORT_MAP + ABS_MOUSE_REPORT_MAP


class Application(dbus.service.Object):
    def __init__(self, bus):
        super().__init__(bus, ROOT)
        self.services = []

    @dbus.service.method(OM, out_signature='a{oa{sa{sv}}}')
    def GetManagedObjects(self):
        managed = {}
        for service in self.services:
            managed[dbus.ObjectPath(service.path)] = service.props()
            for ch in service.characteristics:
                managed[dbus.ObjectPath(ch.path)] = ch.props()
                for d in ch.descriptors:
                    managed[dbus.ObjectPath(d.path)] = d.props()
        return managed


class Service(dbus.service.Object):
    def __init__(self, bus, index, uuid):
        self.path = f'{ROOT}/service{index}'
        super().__init__(bus, self.path)
        self.uuid = iid(uuid)
        self.characteristics = []

    def add(self, bus, uuid, flags, initial=b'', write_callback=None):
        ch = Characteristic(bus, self, len(self.characteristics), uuid,
                            flags, initial, write_callback)
        self.characteristics.append(ch)
        return ch

    def props(self):
        return {GATT_SVC: {'UUID': dbus.String(self.uuid),
                           'Primary': dbus.Boolean(True)}}

    @dbus.service.method(PROP, in_signature='s', out_signature='a{sv}')
    def GetAll(self, iface):
        if iface != GATT_SVC:
            raise ValueError(iface)
        return self.props()[GATT_SVC]


class Characteristic(dbus.service.Object):
    def __init__(self, bus, service, index, uuid, flags, initial, onwrite):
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
        desc = Descriptor(bus, self, len(self.descriptors), uuid, value, flags)
        self.descriptors.append(desc)
        return desc

    def props(self):
        return {GATT_CHR: {
            'Service': dbus.ObjectPath(self.service.path),
            'UUID': dbus.String(self.uuid),
            'Flags': dbus.Array(self.flags, signature='s'),
            'Descriptors': dbus.Array([dbus.ObjectPath(d.path) for d in self.descriptors], signature='o'),
            'Value': barray(self.value),
        }}

    @dbus.service.method(PROP, in_signature='s', out_signature='a{sv}')
    def GetAll(self, iface):
        if iface != GATT_CHR:
            raise ValueError(iface)
        return self.props()[GATT_CHR]

    @dbus.service.method(GATT_CHR, in_signature='a{sv}', out_signature='ay')
    def ReadValue(self, options):
        offset = int(options.get('offset', 0))
        if offset > len(self.value):
            raise dbus.exceptions.DBusException('Invalid offset', name='org.bluez.Error.InvalidOffset')
        return barray(self.value[offset:])

    @dbus.service.method(GATT_CHR, in_signature='aya{sv}', out_signature='')
    def WriteValue(self, val, options):
        if self.onwrite is None:
            raise dbus.exceptions.DBusException('Read-only', name='org.bluez.Error.NotPermitted')
        new_value = bytes(val)
        self.onwrite(new_value)
        self.value = new_value

    @dbus.service.method(GATT_CHR, in_signature='', out_signature='')
    def StartNotify(self):
        self.notifying = True
        print(f'Host subscribed: {self.uuid}  ({self.path})', flush=True)

    @dbus.service.method(GATT_CHR, in_signature='', out_signature='')
    def StopNotify(self):
        self.notifying = False
        print(f'Host unsubscribed: {self.uuid}', flush=True)

    @dbus.service.signal(PROP, signature='sa{sv}as')
    def PropertiesChanged(self, interface, changed, invalidated):
        pass

    def send(self, value):
        self.value = bytes(value)
        if self.notifying:
            self.PropertiesChanged(GATT_CHR, {'Value': barray(self.value)}, [])
            return True
        return False


class Descriptor(dbus.service.Object):
    def __init__(self, bus, characteristic, index, uuid, value, flags):
        self.path = f'{characteristic.path}/desc{index}'
        super().__init__(bus, self.path)
        self.ch = characteristic
        self.uuid = iid(uuid)
        self.value = bytes(value)
        self.flags = flags

    def props(self):
        return {GATT_DESC: {
            'Characteristic': dbus.ObjectPath(self.ch.path),
            'UUID': dbus.String(self.uuid),
            'Flags': dbus.Array(self.flags, signature='s'),
        }}

    @dbus.service.method(PROP, in_signature='s', out_signature='a{sv}')
    def GetAll(self, iface):
        if iface != GATT_DESC:
            raise ValueError(iface)
        return self.props()[GATT_DESC]

    @dbus.service.method(GATT_DESC, in_signature='a{sv}', out_signature='ay')
    def ReadValue(self, options):
        offset = int(options.get('offset', 0))
        return barray(self.value[offset:])


class Advertisement(dbus.service.Object):
    path = f'{ROOT}/advertisement0'

    def __init__(self, bus, device_name):
        super().__init__(bus, self.path)
        self.device_name = device_name

    @dbus.service.method(PROP, in_signature='s', out_signature='a{sv}')
    def GetAll(self, iface):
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
        print('LE advertisement released by BlueZ', flush=True)


class PairingAgent(dbus.service.Object):
    path = f'{ROOT}/agent'

    def __init__(self, bus):
        super().__init__(bus, self.path)

    @dbus.service.method(AGENT, in_signature='', out_signature='')
    def Release(self):
        print('Pairing agent released', flush=True)

    @dbus.service.method(AGENT, in_signature='', out_signature='')
    def Cancel(self):
        print('Pairing cancelled', flush=True)

    @dbus.service.method(AGENT, in_signature='o', out_signature='')
    def RequestAuthorization(self, device):
        print(f'Pairing authorization requested: {device}', flush=True)

    @dbus.service.method(AGENT, in_signature='os', out_signature='')
    def DisplayPinCode(self, device, pincode):
        print(f'\n[PAIRING] Device {device}: PIN = {pincode}', flush=True)
        print('[PAIRING] If Windows asks for this PIN, enter it in Windows.', flush=True)

    @dbus.service.method(AGENT, in_signature='ouq', out_signature='')
    def DisplayPasskey(self, device, passkey, entered):
        if int(entered) == 0:
            print(f'\n[PAIRING] Device {device}: PASSKEY = {int(passkey):06d}', flush=True)
            print('[PAIRING] If Windows asks for this code, enter it in Windows.', flush=True)

    @dbus.service.method(AGENT, in_signature='ou', out_signature='')
    def RequestConfirmation(self, device, passkey):
        print(f'\n[PAIRING] Confirm number on Windows matches Pi: {int(passkey):06d}', flush=True)
        print('[PAIRING] Prototype: confirmation is accepted on Pi side; only pair your own PC.', flush=True)

    @dbus.service.method(AGENT, in_signature='os', out_signature='')
    def AuthorizeService(self, device, uuid):
        print(f'Service authorization: {device}, UUID={uuid}', flush=True)


class PiHID:
    def __init__(self, bus):
        self.app = Application(bus)
        hid = Service(bus, 0, '1812')
        self.app.services.append(hid)

        # Security flags request LE link encryption for HOGP access.
        self.info = hid.add(bus, '2a4a', ['encrypt-read'], bytes([0x11,0x01,0x00,0x02]))
        self.map = hid.add(bus, '2a4b', ['encrypt-read'], REPORT_MAP)
        self.protocol_mode = bytearray([1])
        self.mode = hid.add(bus, '2a4e', ['encrypt-read','encrypt-write','write-without-response'],
                            b'\x01', self.set_mode)
        self.control = hid.add(bus, '2a4c', ['write-without-response','encrypt-write'], b'', lambda v: None)
        self.kb = hid.add(bus, '2a4d', ['encrypt-read','notify','encrypt-notify'], bytes(8))
        self.kb.add_desc(bus, '2908', bytes([1,1]), ('encrypt-read',))
        self.mouse = hid.add(bus, '2a4d', ['encrypt-read','notify','encrypt-notify'], bytes(4))
        self.mouse.add_desc(bus, '2908', bytes([2,1]), ('encrypt-read',))
        # New absolute X/Y mouse (Report ID 3), separate from relative mouse.
        self.abs_mouse = hid.add(bus, '2a4d',
                                 ['encrypt-read','notify','encrypt-notify'], bytes(5))
        self.abs_mouse.add_desc(bus, '2908', bytes([3,1]), ('encrypt-read',))
        self.led = hid.add(bus, '2a4d', ['encrypt-read','encrypt-write','write','write-without-response'],
                           bytes(1), self.set_led)
        self.led.add_desc(bus, '2908', bytes([1,2]), ('encrypt-read',))
        self.boot_kb = hid.add(bus, '2a22', ['encrypt-read','notify','encrypt-notify'], bytes(8))
        self.boot_mouse = hid.add(bus, '2a33', ['encrypt-read','notify','encrypt-notify'], bytes(3))
        self.boot_led = hid.add(bus, '2a32', ['encrypt-write','write','write-without-response'],
                                bytes(1), self.set_led)

        dis = Service(bus, 1, '180a')
        self.app.services.append(dis)
        # Experimental PnP ID only; replace with legitimately assigned identifiers for products.
        dis.add(bus, '2a50', ['encrypt-read'], bytes([0x02,0x6b,0x1d,0x01,0x00,0x01,0x00]))

        battery = Service(bus, 2, '180f')
        self.app.services.append(battery)
        # AC-powered prototype: exposes a fixed nominal 100% value for HOGP discovery.
        battery.add(bus, '2a19', ['encrypt-read'], bytes([100]))

    def set_mode(self, data):
        if len(data) != 1 or data[0] not in (0, 1):
            raise ValueError('bad protocol mode')
        if data[0] != self.protocol_mode[0]:
            keyboard = self.active_keyboard
            if any(keyboard.value):
                keyboard.send(bytes(8))
            if self.protocol_mode[0] == 1 and self.abs_mouse.value[0]:
                self.abs_mouse.send(b'\0' + self.abs_mouse.value[1:])
        self.protocol_mode[:] = data
        print('Protocol mode:', 'boot' if data[0] == 0 else 'report', flush=True)

    def set_led(self, data):
        if data:
            print(f'Keyboard LED state: {data[0]:02x}', flush=True)

    def send_kb(self, report):
        return self.active_keyboard.send(report)

    @property
    def active_keyboard(self):
        return self.kb if self.protocol_mode[0] == 1 else self.boot_kb

    def send_mouse(self, report):
        if self.protocol_mode[0] == 1:
            return self.mouse.send(report)
        return self.boot_mouse.send(report[:3])

    def send_absolute_mouse(self, report):
        return self.protocol_mode[0] == 1 and self.abs_mouse.send(report)

    def subscribed(self):
        return {'keyboard': self.active_keyboard.notifying, 'boot_keyboard': self.boot_kb.notifying,
                'mouse': self.mouse.notifying, 'boot_mouse': self.boot_mouse.notifying,
                'absolute_mouse': self.protocol_mode[0] == 1 and self.abs_mouse.notifying,
                'protocol_mode': 'report' if self.protocol_mode[0] == 1 else 'boot'}



class BleHidController:
    """Owns BLE HID service lifecycle and exposes *sequence-only* input API.

    Args:
      screen_width/height: physical pixel dimensions of Windows primary display.
      device_name: use the same advertised name as previously paired v5.
      adapter: BlueZ adapter, normally hci0.
      require_wait: require explicit wait between every two HID actions.
    """
    def __init__(self, screen_width: int, screen_height: int, *,
                 device_name: str = 'Pi5-ABS-HID', adapter: str = 'hci0',
                 key_pulse_ms: int = KEY_PULSE_MS, require_wait: bool = True):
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
        if not self._running or self._loop is None:
            raise RuntimeError('BLE HID service not running')
        pending = Future()
        def invoke():
            if pending.set_running_or_notify_cancel():
                try:
                    pending.set_result(callback())
                except BaseException as error:
                    pending.set_exception(error)
            return False
        GLib.idle_add(invoke)
        try:
            return pending.result(timeout)
        except TimeoutError:
            if pending.done():
                return pending.result()
            if pending.cancel():
                raise TimeoutError('GLib dispatch timed out before report was sent') from None
            raise TimeoutError('GLib dispatch timed out during report; delivery unknown') from None

    def _send_keyboard(self, report: bytes) -> bool:
        return bool(self._run_glib(lambda: self._hid.send_kb(report)))

    def _send_absolute(self, report: bytes) -> bool:
        return bool(self._run_glib(lambda: self._hid.send_absolute_mouse(report)))

    def _ble_thread(self):
        registered={'agent':False,'gatt':False,'adv':False}
        original={}
        prop=None
        gatt_mgr=None
        adv_mgr=None
        agent_mgr=None
        advert=None
        agent=None
        try:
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
                self._start_error=RuntimeError(f'{label}: {err}')
                print(f'[BLE ERROR] {label}: {err}',flush=True)
                self._ready.set()
                GLib.idle_add(self._loop.quit)

            def adv_ok():
                registered['adv']=True
                self._running=True
                print(f'[BLE] Advertising started: {self.device_name}',flush=True)
                self._ready.set()

            def app_ok():
                registered['gatt']=True
                print('[BLE] GATT HID service registered',flush=True)
                adv_mgr.RegisterAdvertisement(dbus.ObjectPath(advert.path),{},
                    reply_handler=adv_ok, error_handler=lambda e:fail('Advertisement',e))

            gatt_mgr.RegisterApplication(dbus.ObjectPath(ROOT),{},
                reply_handler=app_ok,error_handler=lambda e:fail('GATT registration',e))
            self._loop.run()
        except Exception as e:
            self._start_error=e
            print(f'[BLE ERROR] {type(e).__name__}: {e}',flush=True)
            self._ready.set()
        finally:
            self._running=False
            self.cancel_sequence()
            print('[BLE] Stopping HID service...',flush=True)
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
        """Register GATT/advertisement, start background BlueZ event loop."""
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
        """Snapshot of local subscription flags; not proof of game input processing."""
        if not self._running:
            return {'running':False,'keyboard':False,'absolute_mouse':False,
                    'mouse':False,'boot_keyboard':False,'boot_mouse':False}
        return {'running':True, **self._run_glib(self._hid.subscribed)}

    def _reserve_sequence(self):
        with self._sequence_lock:
            if self._active_cancel is not None:
                return None
            self._active_cancel = threading.Event()
            self._end_of_sequence.clear()
            return self._active_cancel

    def _release_sequence(self):
        with self._sequence_lock:
            self._active_cancel = None
            self._end_of_sequence.set()

    def _execute(self, sequence: list[dict[str,Any]], seed: int | None, cancellation,
                 *, jitter: bool = True) -> SequenceResult:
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
        """Blocking sequential execution. No single-action public API."""
        return self._execute(sequence,time.time_ns(),self._reserve_sequence())

    def submit_sequence(self, sequence: list[dict[str,Any]],
                        on_complete: Callable[[SequenceResult],None] | None=None, *, jitter: bool = True) -> Future:
        """Non-blocking execution: Future[SequenceResult], optional callback."""
        seed=time.time_ns() if jitter else None
        future=Future()
        cancellation = self._reserve_sequence()
        def runner():
            if not future.set_running_or_notify_cancel():
                if cancellation is not None:
                    self._release_sequence()
                return
            try:
                value=self._execute(sequence,seed,cancellation,jitter=jitter)
                future.set_result(value)
                if on_complete is not None:
                    try:on_complete(value)
                    except Exception as e:print('[HID ERROR] completion callback:',e,flush=True)
            except BaseException as e:
                future.set_exception(e)
        try:
            threading.Thread(target=runner,name='BLE-HID-sequence',daemon=True).start()
        except RuntimeError:
            if cancellation is not None:
                self._release_sequence()
            raise
        return future

    def cancel_sequence(self) -> None:
        """Interrupt a running sequence; best-effort release of held input follows."""
        with self._sequence_lock:
            if self._active_cancel is not None:
                self._active_cancel.set()

    def stop(self, timeout: float = 8.0) -> None:
        """Stop sequence and BlueZ service; release inputs if still subscribed."""
        self._stopping=True
        self.cancel_sequence()
        self._end_of_sequence.wait(timeout=min(timeout,4.0))
        if self._running:
            try:
                # Send neutral reports before unregistering GATT.
                # Never send absolute zero coordinates on shutdown: that jumps the cursor.
                self._run_glib(lambda: self._hid.send_kb(bytes(8)))
            except Exception as e:print('[BLE ERROR] neutral report:',e,flush=True)
        if self._loop is not None:
            GLib.idle_add(self._loop.quit)
        if self._run_thread is not None and self._run_thread.is_alive():
            self._run_thread.join(timeout=timeout)
        if self._run_thread is not None and self._run_thread.is_alive():
            print('[BLE ERROR] GLib worker still alive after stop timeout',flush=True)

    def __enter__(self):
        self.start()
        return self

    def __exit__(self,exc_type,exc,tb):
        self.stop()
        return False
