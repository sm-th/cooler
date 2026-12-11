# PlatformIO pre-script: bakes `git describe` into the firmware as FW_VERSION
# ("1.2.0" on a release tag, "1.2.0-3-gabc1234" after it, "-dirty" with local edits).
import subprocess

Import("env")  # noqa: F821  (provided by PlatformIO's SCons)

try:
    version = subprocess.check_output(
        ["git", "describe", "--tags", "--always", "--dirty"], text=True
    ).strip()
except (OSError, subprocess.CalledProcessError):
    version = "0.0.0-dev"

env.Append(CPPDEFINES=[("FW_VERSION", env.StringifyMacro(version.removeprefix("v")))])  # noqa: F821
