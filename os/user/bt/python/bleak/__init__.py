"""bleak for DeviOS: the part of bleak's API (https://github.com/hbldh/bleak, MIT) that programs use --
BleakClient, BleakScanner, BLEDevice, AdvertisementData and the GATT objects -- over DeviOS's own
Bluetooth daemon, dvbt (user/bt; docs/bluetooth.md), instead of BlueZ over D-Bus.

The daemon holds the controller and answers on a Unix socket (/run/dv-bt.sock, or $DVBT_SOCK); the
first client starts it when it is not running (/usr/bin/dvbt --daemon).  Each BleakClient has its own
socket, and its connection ends when that socket closes, so a program that dies leaves no link behind.

What is the same as bleak on Linux: connect() finds the device (a scan for its address when it was
not seen in the last 5 s), connects and discovers every service before it returns; the exceptions
(bleak.exc) and their messages ("Device with address ... was not found.", "not powered on", "failed
to discover services", "Operation already in progress"); disconnected_callback(client); callbacks of
start_notify(char, callback(sender, data)) may be plain functions or coroutines.  What is not here:
pairing (DeviOS never pairs; pair() raises), BR/EDR, long writes (longer than the MTU less 3).
Connections use a 30-50 ms interval and a 6 s supervision timeout (what the hub's lamps need).
"""
import asyncio
import inspect
import os
import subprocess
import uuid as _uuid

from .exc import (BleakBluetoothNotAvailableError, BleakCharacteristicNotFoundError, BleakDeviceNotFoundError,
                  BleakError)

__all__ = ["BleakClient", "BleakScanner", "BLEDevice", "AdvertisementData", "BleakGATTServiceCollection",
           "BleakGATTService", "BleakGATTCharacteristic", "BleakGATTDescriptor", "BleakError",
           "normalize_uuid_str"]
__version__ = "0.22.3+devios"

SOCK = os.environ.get("DVBT_SOCK", "/run/dv-bt.sock")
DVBT = os.environ.get("DVBT", "/usr/bin/dvbt")
_BASE = "-0000-1000-8000-00805f9b34fb"
_PROPS = ((0x01, "broadcast"), (0x02, "read"), (0x04, "write-without-response"), (0x08, "write"),
          (0x10, "notify"), (0x20, "indicate"), (0x40, "authenticated-signed-writes"), (0x80, "extended-properties"))


def normalize_uuid_str(uuid):
    """bleak.uuids.normalize_uuid_str: "fff1" and "0000FFF1-..." both become "0000fff1-0000-1000-8000-00805f9b34fb"."""
    uuid = str(uuid).lower()
    if len(uuid) == 4:
        return "0000" + uuid + _BASE
    if len(uuid) == 8:
        return uuid + _BASE
    return str(_uuid.UUID(uuid))


# ---------------------------------------------------------------------------------------- the daemon's socket
class _Link:
    """One socket to dvbt: requests with a tag, answered "TAG ok ..." / "TAG err CODE text", list lines
    "TAG ..." before the answer; lines "* ..." come by themselves and go to on_event."""

    def __init__(self, reader, writer):
        self._r, self._w = reader, writer
        self._n = 0
        self._wait = {}
        self.on_event = None
        self.on_close = None
        self.closed = False
        self._task = asyncio.ensure_future(self._read())

    @classmethod
    async def open(cls, wait=10.0):
        loop = asyncio.get_running_loop()
        end = loop.time() + wait
        started = False
        while True:
            try:
                r, w = await asyncio.open_unix_connection(SOCK, limit=1 << 20)
                return cls(r, w)
            except (FileNotFoundError, ConnectionRefusedError, OSError) as e:
                if not started:
                    started = True
                    _start_daemon()
                if loop.time() >= end:
                    raise BleakBluetoothNotAvailableError(
                        f"the Bluetooth daemon does not answer ({e}): Bluetooth is not available or not powered on")
                await asyncio.sleep(0.1)

    async def _read(self):
        try:
            while True:
                line = await self._r.readline()
                if not line:
                    break
                line = line.decode("utf-8", "replace").rstrip("\n")
                if line.startswith("* "):
                    if self.on_event:
                        try:
                            self.on_event(line[2:])
                        except Exception:
                            pass
                    continue
                tag, _, rest = line.partition(" ")
                w = self._wait.get(tag)
                if w is None:
                    continue
                if rest.startswith("ok") or rest.startswith("err"):
                    del self._wait[tag]
                    if not w[0].done():
                        w[0].set_result((rest, w[1]))
                else:
                    w[1].append(rest)
        except (asyncio.CancelledError, ConnectionError, OSError):
            pass
        finally:
            self._gone()

    def _gone(self):
        if self.closed:
            return
        self.closed = True
        for fut, _ in self._wait.values():
            if not fut.done():
                fut.set_result(("err disconnected the Bluetooth daemon went away", []))
        self._wait.clear()
        try:
            self._w.close()
        except Exception:
            pass
        if self.on_close:
            try:
                self.on_close()
            except Exception:
                pass

    async def request(self, text, timeout):
        if self.closed:
            return "err disconnected not connected", []
        self._n += 1
        tag = str(self._n)
        fut = asyncio.get_running_loop().create_future()
        self._wait[tag] = (fut, [])
        self._w.write(f"{tag} {text}\n".encode())
        await self._w.drain()
        try:
            return await asyncio.wait_for(fut, timeout)
        finally:
            self._wait.pop(tag, None)

    def close(self):
        self.on_close = None
        if not self.closed:
            self._task.cancel()
            self._gone()


def _start_daemon():
    try:
        log = open("/dev/kmsg", "wb", buffering=0)
    except OSError:
        log = subprocess.DEVNULL
    try:
        subprocess.Popen([DVBT, "--daemon", "--sock", SOCK], stdin=subprocess.DEVNULL, stdout=log, stderr=log,
                         start_new_session=True, close_fds=True)
    except OSError:
        pass
    finally:
        if log is not subprocess.DEVNULL:
            log.close()


def _error(rest, address=None):
    """The exception for an answer "err CODE text"."""
    parts = rest.split(" ", 2)
    code = parts[1] if len(parts) > 1 else "?"
    msg = parts[2] if len(parts) > 2 else rest
    if code == "notfound":
        return BleakDeviceNotFoundError(address, msg)
    if code == "noadapter":
        return BleakBluetoothNotAvailableError(msg)
    if code == "timeout":
        return asyncio.TimeoutError(msg)
    return BleakError(msg)


# ---------------------------------------------------------------------------------------- GATT objects
class BleakGATTDescriptor:
    def __init__(self, characteristic, handle, uuid):
        self.handle, self.uuid = handle, uuid
        self.characteristic_handle, self.characteristic_uuid = characteristic.handle, characteristic.uuid
        self.description = "Client Characteristic Configuration" if uuid.startswith("00002902") else "Unknown"

    def __str__(self):
        return f"{self.uuid} (Handle: {self.handle}): {self.description}"


class BleakGATTCharacteristic:
    def __init__(self, service, handle, props, uuid, cccd, mtu):
        self.service_uuid, self.service_handle = service.uuid, service.handle
        self.handle, self.uuid = handle, uuid
        self._props = props
        self.properties = [name for bit, name in _PROPS if props & bit]
        self.descriptors = [BleakGATTDescriptor(self, cccd, "00002902" + _BASE)] if cccd else []
        self.description = "Unknown"
        self.max_write_without_response_size = max(20, mtu - 3)
        self._cccd = cccd

    def get_descriptor(self, specifier):
        for d in self.descriptors:
            if specifier in (d.handle, d.uuid) or (isinstance(specifier, str) and normalize_uuid_str(specifier) == d.uuid):
                return d
        return None

    def __str__(self):
        return f"{self.uuid} (Handle: {self.handle}): {self.description}"


class BleakGATTService:
    def __init__(self, handle, end, uuid):
        self.handle, self.end_handle, self.uuid = handle, end, uuid
        self.characteristics = []
        self.description = "Unknown"

    def get_characteristic(self, uuid):
        uuid = normalize_uuid_str(uuid)
        for c in self.characteristics:
            if c.uuid == uuid:
                return c
        return None

    def __str__(self):
        return f"{self.uuid} (Handle: {self.handle}): {self.description}"


class BleakGATTServiceCollection:
    def __init__(self):
        self.services, self.characteristics, self.descriptors = {}, {}, {}

    def __iter__(self):
        return iter(self.services.values())

    def __getitem__(self, key):
        return self.get_service(key)

    def get_service(self, specifier):
        if isinstance(specifier, int):
            return self.services.get(specifier)
        uuid = normalize_uuid_str(specifier)
        for s in self.services.values():
            if s.uuid == uuid:
                return s
        return None

    def get_characteristic(self, specifier):
        if isinstance(specifier, int):
            return self.characteristics.get(specifier)
        uuid = normalize_uuid_str(specifier)
        for c in self.characteristics.values():
            if c.uuid == uuid:
                return c
        return None

    def get_descriptor(self, handle):
        return self.descriptors.get(handle)

    @classmethod
    def _from_lines(cls, lines, mtu):
        coll, svc = cls(), None
        for line in lines:
            f = line.split()
            if f[0] == "svc" and len(f) >= 4:
                svc = BleakGATTService(int(f[1], 16), int(f[2], 16), f[3])
                coll.services[svc.handle] = svc
            elif f[0] == "chr" and len(f) >= 6 and svc is not None:
                ch = BleakGATTCharacteristic(svc, int(f[2], 16), int(f[3], 16), f[5], int(f[4], 16), mtu)
                svc.characteristics.append(ch)
                coll.characteristics[ch.handle] = ch
                for d in ch.descriptors:
                    coll.descriptors[d.handle] = d
        return coll


# ---------------------------------------------------------------------------------------- devices, advertisements
class BLEDevice:
    def __init__(self, address, name=None, details=None, rssi=0, **kwargs):
        self.address, self.name, self.details, self._rssi = address, name, details, rssi

    @property
    def rssi(self):
        return self._rssi

    def __str__(self):
        return f"{self.address}: {self.name}"

    def __repr__(self):
        return f"BLEDevice({self.address}, {self.name})"


class AdvertisementData:
    def __init__(self, local_name=None, manufacturer_data=None, service_data=None, service_uuids=None, tx_power=None,
                 rssi=0, platform_data=()):
        self.local_name = local_name
        self.manufacturer_data = manufacturer_data or {}
        self.service_data = service_data or {}
        self.service_uuids = service_uuids or []
        self.tx_power, self.rssi, self.platform_data = tx_power, rssi, platform_data

    def __repr__(self):
        return f"AdvertisementData(local_name={self.local_name!r}, rssi={self.rssi})"


def _parse_ad(data):
    name, manu, sdata, uuids, tx = None, {}, {}, [], None
    i = 0
    while i + 1 < len(data):
        ln = data[i]
        if ln == 0 or i + 1 + ln > len(data):
            break
        t, v = data[i + 1], data[i + 2:i + 1 + ln]
        if t in (0x08, 0x09):
            name = v.decode("utf-8", "replace")
        elif t in (0x02, 0x03):
            uuids += [normalize_uuid_str(f"{int.from_bytes(v[k:k + 2], 'little'):04x}") for k in range(0, len(v) - 1, 2)]
        elif t in (0x06, 0x07):
            uuids += [str(_uuid.UUID(bytes=bytes(reversed(v[k:k + 16])))) for k in range(0, len(v) - 15, 16)]
        elif t == 0x0A and v:
            tx = int.from_bytes(v[:1], "little", signed=True)
        elif t == 0x16 and len(v) >= 2:
            sdata[normalize_uuid_str(f"{int.from_bytes(v[:2], 'little'):04x}")] = bytes(v[2:])
        elif t == 0xFF and len(v) >= 2:
            manu[int.from_bytes(v[:2], "little")] = bytes(v[2:])
        i += 1 + ln
    return name, manu, sdata, uuids, tx


def _adv(fields):
    """("ADDR", "TYPE", "RSSI", "EVTYPE", "NAMEHEX", "DATAHEX") -> (BLEDevice, AdvertisementData)"""
    addr, atype, rssi = fields[0], fields[1], int(fields[2])
    name = bytes.fromhex(fields[4]).decode("utf-8", "replace") if fields[4] != "-" else None
    data = bytes.fromhex(fields[5]) if fields[5] != "-" else b""
    adname, manu, sdata, uuids, tx = _parse_ad(data)
    name = name or adname
    dev = BLEDevice(addr, name, {"address_type": atype}, rssi)
    return dev, AdvertisementData(name, manu, sdata, uuids, tx, rssi, (atype,))


class BleakScanner:
    def __init__(self, detection_callback=None, service_uuids=None, scanning_mode="active", **kwargs):
        self._cb = detection_callback
        self._uuids = [normalize_uuid_str(u) for u in service_uuids] if service_uuids else None
        self._active = scanning_mode != "passive"
        self._link = None
        self._seen = {}

    async def __aenter__(self):
        await self.start()
        return self

    async def __aexit__(self, *exc):
        await self.stop()

    def register_detection_callback(self, callback):
        self._cb = callback

    def _event(self, line):
        f = line.split()
        if f[0] != "adv" or len(f) < 7:
            return
        dev, ad = _adv(f[1:7])
        if self._uuids and not set(self._uuids) & set(ad.service_uuids):
            return
        self._seen[dev.address] = (dev, ad)
        if self._cb:
            r = self._cb(dev, ad)
            if inspect.isawaitable(r):
                asyncio.ensure_future(r)

    async def start(self):
        self._link = await _Link.open()
        self._link.on_event = self._event
        rest, _ = await self._link.request("scan on active" if self._active else "scan on", 10)
        if rest.startswith("err"):
            self._link.close()
            self._link = None
            raise _error(rest)

    async def stop(self):
        if self._link:
            try:
                await self._link.request("scan off", 5)
            except Exception:
                pass
            self._link.close()
            self._link = None

    @property
    def discovered_devices(self):
        return [d for d, _ in self._seen.values()]

    @property
    def discovered_devices_and_advertisement_data(self):
        return dict(self._seen)

    @classmethod
    async def discover(cls, timeout=5.0, *, return_adv=False, **kwargs):
        async with cls(**kwargs) as s:
            await asyncio.sleep(timeout)
        return s.discovered_devices_and_advertisement_data if return_adv else s.discovered_devices

    @classmethod
    async def find_device_by_filter(cls, filterfunc, timeout=10.0, **kwargs):
        found = asyncio.get_running_loop().create_future()

        def cb(d, ad):
            if not found.done() and filterfunc(d, ad):
                found.set_result(d)
        async with cls(detection_callback=cb, **kwargs):
            try:
                return await asyncio.wait_for(found, timeout)
            except asyncio.TimeoutError:
                return None

    @classmethod
    async def find_device_by_address(cls, device_identifier, timeout=10.0, **kwargs):
        a = device_identifier.upper()
        return await cls.find_device_by_filter(lambda d, ad: d.address.upper() == a, timeout, **kwargs)

    @classmethod
    async def find_device_by_name(cls, name, timeout=10.0, **kwargs):
        return await cls.find_device_by_filter(lambda d, ad: ad.local_name == name, timeout, **kwargs)


# ---------------------------------------------------------------------------------------- the client
class BleakClient:
    def __init__(self, address_or_ble_device, disconnected_callback=None, services=None, *, timeout=10.0, **kwargs):
        dev = address_or_ble_device
        self.address = (dev.address if isinstance(dev, BLEDevice) else str(dev)).upper()
        self._timeout = timeout
        self._disc_cb = disconnected_callback
        self._link = None
        self._id = None
        self._mtu = 23
        self._ntf = {}
        self.services = BleakGATTServiceCollection()

    def __str__(self):
        return f"BleakClient, {self.address}"

    async def __aenter__(self):
        await self.connect()
        return self

    async def __aexit__(self, *exc):
        await self.disconnect()

    @property
    def is_connected(self):
        return self._id is not None and self._link is not None and not self._link.closed

    @property
    def mtu_size(self):
        return self._mtu

    def set_disconnected_callback(self, callback, **kwargs):
        self._disc_cb = callback

    async def connect(self, **kwargs):
        timeout = kwargs.get("timeout", self._timeout)
        if self.is_connected:
            return True
        link = await _Link.open()
        try:
            rest, lines = await link.request(f"connect {self.address} {int(timeout * 1000)}", timeout + 60)
        except BaseException:
            link.close()
            raise
        if rest.startswith("err"):
            link.close()
            raise _error(rest, self.address)
        f = rest.split()
        self._id, self._mtu = int(f[1]), int(f[2])
        self.services = BleakGATTServiceCollection._from_lines(lines, self._mtu)
        self._link = link
        link.on_event = self._event
        link.on_close = self._lost
        return True

    def _event(self, line):
        f = line.split()
        if f[0] == "ntf" and len(f) >= 4 and self._id is not None and int(f[1]) == self._id:
            handle = int(f[2], 16)
            cb = self._ntf.get(handle)
            if cb:
                data = bytearray.fromhex(f[3]) if f[3] != "-" else bytearray()
                r = cb(self.services.get_characteristic(handle), data)
                if inspect.isawaitable(r):
                    asyncio.ensure_future(r)
        elif f[0] == "gone" and len(f) >= 2 and self._id is not None and int(f[1]) == self._id:
            self._lost()

    def _lost(self):
        if self._id is None:
            return
        self._id = None
        link, self._link = self._link, None
        if link:
            link.close()
        self._ntf.clear()
        if self._disc_cb:
            self._disc_cb(self)

    async def disconnect(self):
        if self._link is not None and self._id is not None:
            try:
                await self._link.request(f"disconnect {self._id}", 5)
            except Exception:
                pass
        self._lost()
        return True

    async def pair(self, *args, **kwargs):
        raise BleakError("pairing is not supported on DeviOS")

    async def unpair(self):
        raise BleakError("pairing is not supported on DeviOS")

    async def get_services(self, **kwargs):
        return self.services

    def _char(self, spec):
        if isinstance(spec, BleakGATTCharacteristic):
            return spec
        ch = self.services.get_characteristic(spec if isinstance(spec, int) else str(spec))
        if ch is None:
            raise BleakCharacteristicNotFoundError(spec)
        return ch

    async def _ask(self, text):
        if not self.is_connected:
            raise BleakError("Not connected")
        rest, _ = await self._link.request(text, 30)
        if rest.startswith("err"):
            raise _error(rest, self.address)
        return rest

    async def read_gatt_char(self, char_specifier, **kwargs):
        rest = await self._ask(f"read {self._id} {self._char(char_specifier).handle}")
        v = rest[3:].strip()
        return bytearray.fromhex(v) if v and v != "-" else bytearray()

    async def write_gatt_char(self, char_specifier, data, response=None):
        ch = self._char(char_specifier)
        if response is None:
            response = "write" in ch.properties
        hx = bytes(data).hex() or "-"
        await self._ask(f"{'write' if response else 'writecmd'} {self._id} {ch.handle} {hx}")

    async def read_gatt_descriptor(self, handle, **kwargs):
        rest = await self._ask(f"read {self._id} {handle}")
        v = rest[3:].strip()
        return bytearray.fromhex(v) if v and v != "-" else bytearray()

    async def write_gatt_descriptor(self, handle, data):
        await self._ask(f"write {self._id} {handle} {bytes(data).hex() or '-'}")

    async def start_notify(self, char_specifier, callback, **kwargs):
        ch = self._char(char_specifier)
        how = 1 if "notify" in ch.properties else 2
        self._ntf[ch.handle] = callback
        try:
            await self._ask(f"notify {self._id} {ch.handle} {how}")
        except BaseException:
            self._ntf.pop(ch.handle, None)
            raise

    async def stop_notify(self, char_specifier):
        ch = self._char(char_specifier)
        self._ntf.pop(ch.handle, None)
        await self._ask(f"notify {self._id} {ch.handle} 0")
