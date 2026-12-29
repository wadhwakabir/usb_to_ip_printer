"""
PlatformIO pre-build script: load_env.py
Reads .env from the project root and injects STA_SSID / STA_PASS as
-D build flags so they are available as compile-time string literals.
The .env file is gitignored; if it doesn't exist the flags are simply
not added and the firmware falls back to the captive-portal flow.
"""
import os

Import("env")  # noqa: F821  (PlatformIO SCons global)

env_path = os.path.join(env["PROJECT_DIR"], ".env")
if not os.path.isfile(env_path):
    print("load_env.py: no .env file found, skipping WiFi pre-seed")
else:
    pairs = {}
    with open(env_path) as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            if "=" in line:
                k, _, v = line.partition("=")
                pairs[k.strip()] = v.strip()

    for key in ("STA_SSID", "STA_PASS"):
        if key in pairs and pairs[key] not in ("", f"Your{key.title()}"):
            env.Append(CPPDEFINES=[(key, f'\\"{pairs[key]}\\"')])
            print(f"load_env.py: injected {key}")
        else:
            print(f"load_env.py: {key} not set, skipping")
