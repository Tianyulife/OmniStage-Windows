#include <cstdio>
#include <cstring>
#include <frida-core.h>
int main() {
    static_assert(sizeof(void*) == 8);
    frida_init();
    auto version = frida_version_string();
    std::printf("Frida Core %s, x64\n", version);
    bool ok = std::strcmp(version, "17.31.0") == 0;
    frida_deinit();
    return ok ? 0 : 1;
}
