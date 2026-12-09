/*
 * 基线（c04d9ca 原样 refcount2）单线程负对照：
 * 减到零回收一次后再减一次，计数必须变成 -1 —— 题面“计数变成负一”。
 * 用 acceptance/buggy/legacy/refcount2.{h,c} 编译。
 */
#include <stdio.h>
#include "refcount2.h"

static int destroyed = 0;
static void on_destroy(void *p) { (void)p; destroyed++; }

int main(void) {
    setbuf(stdout, NULL);
    rc_t o;
    rc_init(&o, on_destroy); /* rc = 1 */

    int r1 = rc_put(&o);     /* 1 -> 0：唯一一次合法回收 */
    int rc1 = o.rc;          /* 语句分开读，避开实参求值顺序陷阱 */
    printf("legacy: first put ret=%d rc=%d destroyed=%d\n",
           r1, rc1, destroyed);

    int r2 = rc_put(&o);     /* 零之后再减：基线无防护 */
    int rc2 = o.rc;
    printf("legacy: extra put ret=%d rc=%d destroyed=%d\n",
           r2, rc2, destroyed);

    if (rc1 == 0 && destroyed == 1 && rc2 < 0) {
        printf("LEGACY_DEFECT_CONFIRMED: 零后再减计数=%d（要求恒 >=0），"
               "且基线下重复释放路径无防护\n", rc2);
        return 0;
    }
    printf("LEGACY_DEFECT_NOT_OBSERVED: rc1=%d destroyed=%d rc2=%d\n",
           rc1, destroyed, rc2);
    return 1;
}
