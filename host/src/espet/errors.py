"""Errors, each with the exit code the CLI uses for it."""


class EspetError(Exception):
    exit_code = 1


class NotFound(EspetError):
    """No such device, or it cannot be reached."""

    exit_code = 3


class NoAnswer(NotFound):
    """Contact was made but no reply came, so a request may have taken effect."""


class RolledBack(EspetError):
    """New firmware was installed, but the device went back to the old one."""

    exit_code = 4


class Rejected(EspetError):
    """The device answered, and refused."""

    def __init__(self, message: str, status: int = 0):
        super().__init__(message)
        self.status = status
