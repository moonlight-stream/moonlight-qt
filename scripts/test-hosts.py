"""Run with python scripts/test-hosts.py /path/to/moonlight."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    moonlight = Path(sys.argv[1]).resolve(strict=True)
    with tempfile.TemporaryDirectory() as directory:
        profile = Path(directory)
        (profile / "portable.dat").touch()
        settings = profile / "Moonlight Game Streaming Project" / "Moonlight.ini"
        settings.parent.mkdir()

        def hosts():
            result = subprocess.run(
                [moonlight, "hosts"], cwd=profile, capture_output=True, text=True,
                env=dict(os.environ, QT_QPA_PLATFORM="offscreen"), timeout=15, check=True,
            )
            return result.stdout.splitlines()

        assert hosts() == []
        settings.write_text(
            r"""[hosts]
size=2
1\uuid=first
1\localaddress=192.0.2.1
1\remoteaddress=203.0.113.1
2\uuid=second
2\manualaddress=2001:db8::2
2\manualport=48001
""",
            encoding="utf-8",
        )
        assert hosts() == ["192.0.2.1", "[2001:db8::2]:48001"]

        with settings.open("a", encoding="utf-8") as ini:
            ini.write("\n[hostsbackup]\nsize=1\n1\\uuid=backup\n1\\remoteaddress=192.0.2.3\n")
        assert hosts() == ["192.0.2.3"]


if __name__ == "__main__":
    main()
