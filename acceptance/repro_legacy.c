/*
 * 遗留缺陷复现：git 基线 c04d9ca 中 src/timerwheel.c 的原始八槽计数桩，
 * 逻辑逐字保留（tw_add 不对 TWHEEL 取模，n=13 时写 due[pos+n] 越界，
 * 越界计数落在 tw_t 之外，tw_tick 只读 due[0..7]，于是 n=13 永久丢失）。
 *
 * 普通编译运行：观察到 n=13 在 20 拍内从未返回 -> 复现“挂十三格不触发”。
 * ASan/UBSan 编译运行：越界写被立即捕获（stack-buffer-overflow）。
 * 这是对照证据，不是验收闸门；修复后的实现见 src/timerwheel.c。
 */
#include <stdio.h>

#define TWHEEL 8
typedef struct {
    int due[TWHEEL];
    int pos;
} legacy_t;

static void leg_init(legacy_t *t) {
    for (int i = 0; i < TWHEEL; i++)
        t->due[i] = 0;
    t->pos = 0;
}

/* 与基线完全一致的缺陷实现 */
static int leg_add(legacy_t *t, int n) {
    int slot = t->pos + n; /* 没有对 TWHEEL 取模，n 大时越界 */
    t->due[slot]++;
    return slot;
}

static int leg_tick(legacy_t *t) {
    int d = t->due[t->pos];
    t->due[t->pos] = 0;
    t->pos = (t->pos + 1) % TWHEEL;
    return d;
}

int main(void) {
    setbuf(stdout, NULL);
    legacy_t t;
    leg_init(&t);
    int s3 = leg_add(&t, 3);
    int s13 = leg_add(&t, 13);
    printf("legacy: add(3)  -> phantom slot %d\n", s3);
    printf("legacy: add(13) -> phantom slot %d (wheel size %d)\n", s13, TWHEEL);

    int fired3 = 0, fired13 = 0;
    for (int b = 1; b <= 20; b++) {
        int d = leg_tick(&t);
        if (d)
            printf("legacy: beat %d returned %d\n", b, d);
        /* 基线轮没有身份信息；n=3 的计数在第 4 次 tick（旧的先处理后推进
         * 约定）从 due[3] 返回；越界的 due[13] 永远不会被读到。 */
        if (b == 4 && d == 1)
            fired3 = 1;
        (void)fired13;
    }
    printf("LEGACY VERDICT: n=3 delivered=%d ; n=13 never read back -> LOST\n",
           fired3);
    return 0;
}
