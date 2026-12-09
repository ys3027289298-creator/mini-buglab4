#include "lsmmerge.h"
int lsm_merge(rec_t *recs, int n, rec_t *out, int cap) {
    int m = 0;
    for (int i = 0; i < n; i++) {
        int found = -1;
        for (int j = 0; j < m; j++) if (out[j].key == recs[i].key) { found = j; break; }
        if (found >= 0) {
            /* 只按层号覆盖，没判同层时后写的胜 */
            if (recs[i].lvl < out[found].lvl) out[found] = recs[i];
        } else {
            if (m < cap) out[m++] = recs[i];
        }
    }
    return m;
}
