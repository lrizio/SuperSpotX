# Keeps the name of your user folder out of the firmware: the compiler stores source file paths in error messages,
# so this shortens them (C:/Users/<you>/.platformio/... becomes pio/...). It changes nothing else.
import os
Import("env")

def add(folder, short):
    p = os.path.abspath(folder).replace("\\", "/").rstrip("/")
    for form in ([p, "/" + p] if ":" in p else [p]):          # some files are stored as "/C:/..."
        env.Append(CCFLAGS=["-fmacro-prefix-map=%s=%s" % (form, short)])

add(os.path.expanduser("~"), "home")                          # the last match wins, so the general one goes first
add(env.subst("$PROJECT_CORE_DIR"), "pio")
add(env.subst("$PROJECT_PACKAGES_DIR"), "pio/packages")
add(env.subst("$PROJECT_DIR"), ".")
