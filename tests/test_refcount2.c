#include <stdio.h>
#include "refcount2.h"
static int destroyed = 0;
static void on_destroy(void *p) { (void)p; destroyed++; }
int main(void) {
    setbuf(stdout, NULL);
    rc_t o;
    rc_init(&o, on_destroy);
    rc_get(&o);
    printf("refcount2: put=%d rc=%d\n", rc_put(&o), o.rc);
    printf("refcount2: put=%d rc=%d destroyed=%d\n", rc_put(&o), o.rc, destroyed);
    /* 多放一次 */
    printf("refcount2: extra put=%d rc=%d destroyed=%d\n", rc_put(&o), o.rc, destroyed);
    return 0;
}
