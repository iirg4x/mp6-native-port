#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
#include <string.h>
#include "game/object.h"
#include "game/gamework.h"
#include "game/memory.h"
#include "game/board/capevent_work.h"
static size_t allocated;
void *HuMemDirectMallocNum(HEAPID heap, s32 bytes, u32 number)
{
    (void)heap; (void)number;
    allocated=bytes;
    return malloc(bytes);
}
#include "board_subject.inc"
/* The event payload follows the flags word, and the effect pointers end the
 * record: a copy sized by anything but sizeof(CAPWORK) would cut them off. */
_Static_assert(offsetof(CAPWORK,eventData)==offsetof(CAPWORK,flags)+sizeof(CAPWORKFLAG), "payload moved");
_Static_assert(offsetof(CAPWORK,capLoseObj)+sizeof(OMOBJ *)<=sizeof(CAPWORK), "last pointer outside record");
#define CHECK(c) do { if (!(c)) { printf("FAIL %d: %s\n", __LINE__, #c); return 1; } } while (0)
int main(void)
{
    CAPWORK work, expected;
    OMOBJ obj={0};
    memset(&work,0x5a,sizeof(work));
    expected=work;
    for (int i=0;i<4;i++) work.eventData[i+2]=i+123;
    memcpy((unsigned char *)&expected+offsetof(CAPWORK,eventData)+2*sizeof(int),
           &work.eventData[2],4*sizeof(int));
    CHECK(memcmp(&expected,&work,sizeof(work))==0);
    CHECK(work.objWork.bgId==expected.objWork.bgId);
    subject_copy(&obj,&work);
    CHECK(allocated==sizeof(CAPWORK));
    CHECK(memcmp(obj.data,&work,sizeof(work))==0);
    CHECK(((CAPWORK *)obj.data)->capLoseObj==work.capLoseObj);
    free(obj.data);
    puts("capsule native layout and full event copy: PASS");
    return 0;
}
