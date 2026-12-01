#include "aqua/c_api/aqua_capi.h"

int main(void)
{
    const char* version = aqua_version();
    const char* git_hash = aqua_git_hash();
    const uint32_t abi_version = aqua_client_abi_version();
    // 链接哨兵：该符号必须始终以 C 符号可见（定义若误入匿名 namespace，
    // 只有 Android JNI 链接会报 undefined，Windows 无调用点不暴露）。
    aqua_set_log_level(AQUA_LOG_INFO);
    return version == 0 || git_hash == 0 || abi_version == 0;
}
