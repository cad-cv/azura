// Shared dependency with initialized TLS and a multi-page zero-fill tail.
// Each worker calls counter to access its own instance.
static _Thread_local int value = 41;
static volatile char tail[32768];
int *counter(void) { return &value; }
int check_bss(void)
{
    for (unsigned i = 0; i < sizeof tail; i++)
        if (tail[i])
            return 0;
    tail[sizeof tail - 1] = 1;
    return 1;
}
