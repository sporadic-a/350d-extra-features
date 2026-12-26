/* Stands in for 350d/headers.h in the host test. */
#include <stdio.h>
#include <time.h>
unsigned long tickGet(void);
void SleepTask(long msec);
int  CreateTask(const char *name, int prio, int stack, void *entry, long arg);
