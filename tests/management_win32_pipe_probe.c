/* No libmetadesk or desktop DLLs: a second user in SSH session 0 must reach
 * the pipe open without needing access to the caller's desktop. */
#include <windows.h>
#include <sddl.h>
#include <stdbool.h>
#include <string.h>

int main(int argc, char **argv) {
    if (argc != 4) return 1;
    bool owner = !strcmp(argv[3],"owner");
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&token)) return 1;
    union {
        TOKEN_USER user;
        BYTE bytes[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    } identity;
    DWORD size;
    BOOL got_user = GetTokenInformation(token,TokenUser,&identity,sizeof(identity),&size);
    CloseHandle(token);
    PSID expected;
    if (!got_user || !ConvertStringSidToSidA(argv[2],&expected)) return 1;
    bool valid = !!EqualSid(identity.user.User.Sid,expected) == owner;
    LocalFree(expected);
    if (!valid) return 1;

    /* Same access and SQOS as the production client. Exit 5 can only
     * originate here, before writing any management request. */
    HANDLE pipe = CreateFileA(argv[1],FILE_GENERIC_READ | FILE_WRITE_DATA,0,NULL,
        OPEN_EXISTING,FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,NULL);
    if (pipe == INVALID_HANDLE_VALUE) return (int)GetLastError();
    CloseHandle(pipe);
    return 0;
}
