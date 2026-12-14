/* system.dll: Win32 services a mod uses, called from wine_tests.cpp. */
#include <winsock2.h>
#include <windows.h>

__declspec(dllexport) DWORD tick(void)
{
    return GetTickCount();
}

/* The bytes read, or minus the Win32 error. */
__declspec(dllexport) int read_file(const char *path, char *buffer, int size)
{
    HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    DWORD got = 0;
    BOOL ok;

    if (file == INVALID_HANDLE_VALUE) return -(int)GetLastError();
    ok = ReadFile(file, buffer, size, &got, NULL);
    CloseHandle(file);
    return ok ? (int)got : -(int)GetLastError();
}

static DWORD WINAPI twice(void *arg)
{
    Sleep(1);
    return *(DWORD *)arg * 2;
}

/* Four threads, each returning twice its value: the sum, or a negative step. */
__declspec(dllexport) int threads(int value)
{
    HANDLE handles[4];
    DWORD values[4], code, sum = 0;
    int i;

    for (i = 0; i < 4; i++)
    {
        values[i] = value + i;
        if (!(handles[i] = CreateThread(NULL, 0, twice, &values[i], 0, NULL))) return -1;
    }
    if (WaitForMultipleObjects(4, handles, TRUE, 10000) != WAIT_OBJECT_0) return -2;
    for (i = 0; i < 4; i++)
    {
        if (!GetExitCodeThread(handles[i], &code)) return -3;
        sum += code;
        CloseHandle(handles[i]);
    }
    return sum;
}

/* A UDP datagram to itself on the loopback interface: 1, or a negative step. */
__declspec(dllexport) int udp_loopback(void)
{
    struct sockaddr_in address = { AF_INET };
    int length = sizeof(address), result = 1;
    char buffer[8];
    WSADATA data;
    SOCKET s;

    if (WSAStartup(MAKEWORD(2, 2), &data)) return -1;
    if ((s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)) == INVALID_SOCKET) result = -2;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (result > 0 && bind(s, (struct sockaddr *)&address, sizeof(address))) result = -3;
    if (result > 0 && getsockname(s, (struct sockaddr *)&address, &length)) result = -4;
    if (result > 0 && sendto(s, "ping", 4, 0, (struct sockaddr *)&address, length) != 4) result = -5;
    if (result > 0 && (recv(s, buffer, sizeof(buffer), 0) != 4 || memcmp(buffer, "ping", 4))) result = -6;
    if (s != INVALID_SOCKET) closesocket(s);
    WSACleanup();
    return result;
}

/* QueryPerformanceCounter, a system call, in a loop: the last value. */
__declspec(dllexport) LONGLONG counter_loop(int count)
{
    LARGE_INTEGER value = { 0 };
    while (count-- > 0) QueryPerformanceCounter(&value);
    return value.QuadPart;
}
