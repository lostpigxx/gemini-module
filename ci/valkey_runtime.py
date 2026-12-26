"""The Valkey runtime used for reproducible CI, soak and benchmark runs."""

import sys


VERSION = "9.1.5"


def require_runtime(banner: str) -> None:
    if not isinstance(banner, str) or banner.split()[:3] != ["Valkey", "server", f"v={VERSION}"]:
        raise ValueError(f"Expected Valkey {VERSION}, got {banner!r}. Update valkey-server or rebuild the image.")


if __name__ == "__main__":
    try:
        require_runtime(sys.argv[1])
    except ValueError as error:
        sys.exit(str(error))
