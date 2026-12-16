# PlatformIO pre-script: builds the Wi-Fi update key from ota.ini into the firmware (never printed).
# No ota.ini: the firmware is built without a key and refuses updates over Wi-Fi.
import configparser
import os

Import("env")  # noqa: F821  (PlatformIO)

path = os.path.join(env.subst("$PROJECT_DIR"), "ota.ini")  # noqa: F821
key = ""
if os.path.exists(path):
    c = configparser.ConfigParser()
    c.read(path)
    key = c.get("ota", "key", fallback="").strip()
if len(key) < 16 or not key.isalnum():
    print("ota_key.py: no usable key in ota.ini (16+ letters/digits): Wi-Fi updates will be refused")
    key = ""
env.Append(CPPDEFINES=[("OTA_KEY", '\\"%s\\"' % key)])  # noqa: F821
