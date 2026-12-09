#include "logrot.h"

void rot_init(rot_t *r, unsigned long limit) {
    r->bytes = 0;
    r->limit = limit;
    r->gen = 0;
}

unsigned long rot_total(const rot_t *r) {
    /* 每滚一次封掉一个写满 limit 的段：gen 个已封段 + 当前段 bytes。 */
    return (unsigned long)r->gen * r->limit + r->bytes;
}

int rot_write(rot_t *r, unsigned long n) {
    int rolled = 0;

    /*
     * 一次写入可能本身就远超段上限（现场为 350B / 上限 100B）。
     * 必须按段容量循环切分：当前段先补齐到 limit 并封段，滚动后新段
     * 的 bytes 从 0 开始，剩余字节继续写入，直到剩余量能放进当前段。
     *
     * 旧实现只做一次 if、且滚动后把 bytes 直接清 0，于是：
     *   - 350B 只滚 1 次（应滚 3 次，封 3 个 100B 段）；
     *   - 超出的 250B 被清零丢弃，段总量比写入总量少 250。
     */
    while (n > 0) {
        unsigned long room = r->limit - r->bytes; /* 不变量 bytes <= limit */

        if (n <= room) {
            /* 剩余字节可以全部落入当前段（n == room 时恰好写满，不滚）。 */
            r->bytes += n;
            break;
        }

        /* n > room：先用 room 字节把当前段写满，封段并滚动。 */
        n -= room;
        r->bytes = r->limit;
        r->gen++;
        rolled++;

        /* 滚动之后的新段从零开始算，剩余 n 由下一轮写入。 */
        r->bytes = 0;
    }

    return rolled;
}
