/* The main image of a process the bridge runs Wine in: Wine needs an i386 executable to
 * start from. Its entry point never runs; the host owns the first thread. */
int __stdcall start(void)
{
    return 0;
}
