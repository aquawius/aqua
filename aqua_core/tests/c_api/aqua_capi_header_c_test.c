#include "aqua/c_api/aqua_capi.h"

int main(void)
{
    const char* version = aqua_version();
    const char* git_hash = aqua_git_hash();
    const uint32_t abi_version = aqua_client_abi_version();
    return version == 0 || git_hash == 0 || abi_version == 0;
}
