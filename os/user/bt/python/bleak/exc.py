"""bleak.exc for DeviOS: the exceptions bleak's programs catch (bleak is MIT-licensed; these mirror its names)."""


class BleakError(Exception):
    """Base class of every error here."""


class BleakCharacteristicNotFoundError(BleakError):
    def __init__(self, char_specifier):
        super().__init__(f"Characteristic {char_specifier} was not found!")
        self.char_specifier = char_specifier


class BleakDeviceNotFoundError(BleakError):
    def __init__(self, identifier, *args):
        super().__init__(*args or (f"Device with address {identifier} was not found.",))
        self.identifier = identifier


class BleakBluetoothNotAvailableError(BleakError):
    def __init__(self, msg="Bluetooth is not available", reason=None):
        super().__init__(msg)
        self.reason = reason


class BleakDBusError(BleakError):
    """Never raised on DeviOS (there is no D-Bus); here so that `except BleakDBusError` still parses."""

    def __init__(self, dbus_error="", error_body=()):
        super().__init__(dbus_error)
        self.dbus_error = dbus_error
        self.dbus_error_details = None
