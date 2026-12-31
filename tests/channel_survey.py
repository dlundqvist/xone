# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the driver's actual selection loop with a simulated clock and radio."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'transport/mt76.c').read_text()
loop = source[source.index('static int xone_mt76_busy_score('):
              source.index('static int xone_mt76_init_channels(')]
mock = r"""
#include <assert.h>
#include <stdbool.h>
#include <errno.h>
#define MT_PHY_BW_20 0
#include <string.h>
#define DIV_ROUND_CLOSEST(x, y) (((x) + (y) / 2) / (y))
typedef unsigned int u32;
typedef long long s64, ktime_t;
#define dev_warn(...) ((void)0)
#define dev_info(...)
#define dev_dbg(...)
#define XONE_MT_NUM_CHANNELS 3
enum { MT_CH_BUSY, MT_CH_IDLE };
struct xone_mt76_channel { unsigned char index, power, bandwidth; };
struct xone_mt76 {
    struct xone_mt76_channel channels[3], *channel;
    int pos;
    bool channel_fixed;
};
static struct xone_mt76_channel xone_mt76_channels[] = {
    { .index = 1,   .power = 30, .bandwidth = MT_PHY_BW_20 },
    { .index = 36,  .power = 10, .bandwidth = 1 },
    { .index = 149, .power = 15, .bandwidth = 1 },
};
static unsigned channel_param, busy[] = {90000,1000,30000};
static int fail_read = -1, fail_switch = -1, reads;
static ktime_t now;
#define usleep_range(lo, hi) (now += (lo))
#define msleep(ms) (now += (ms)*1000)
#define ktime_get() now
#define ktime_us_delta(a,b) ((a)-(b))
#define xone_mt76_get_channel_power(mt,chan) 0
static int xone_mt76_switch_channel(struct xone_mt76 *mt, struct xone_mt76_channel *c)
{
    mt->pos = c - mt->channels;
    return mt->pos == fail_switch ? -5 : 0;
}
static int xone_mt76_read_register(struct xone_mt76 *mt, int reg, u32 *out)
{
    reads++;
    if (mt->pos == fail_read) return -5;
    *out = reg == MT_CH_BUSY ? busy[mt->pos] : 130000 - busy[mt->pos];
    return 0;
}
"""
cases = r"""
static struct xone_mt76 radio;

static void picks(unsigned int channel)
{
    assert(xone_mt76_evaluate_channels(&radio) == 0);
    assert(radio.channel && radio.channel->index == channel);
}

int main(void)
{

    assert(xone_mt76_busy_score(0,0,130000) < 0);
    assert(xone_mt76_busy_score(~0U,1,130000) < 0);
    assert(xone_mt76_busy_score(65000,65000,130000) == 500);
    assert(xone_mt76_busy_score(0,130000,600000) < 0);
    picks(36);
    assert(reads == 12 && now == 450000);
    channel_param = 1;
    picks(1);
    assert(reads == 12 && now == 450000);
    assert(radio.channel_fixed);
    /* An unsupported override skips the survey. Upstream prefers
     * powered 5 GHz channels, so 149 beats both 36 and 2.4 GHz channel 1.
     */
    channel_param = 99;
    picks(149);
    assert(!radio.channel_fixed);
    assert(reads == 12);
    xone_mt76_channels[1].power = xone_mt76_channels[2].power = 0;
    picks(1);
    xone_mt76_channels[1].power = 10;
    xone_mt76_channels[2].power = 15;

    channel_param = 0;
    busy[2] = 1000;
    picks(149);
    busy[1] = 0;
    picks(36);
    xone_mt76_channels[1].power = 0;
    picks(149);
    xone_mt76_channels[1].power = 10;
    /* A late USB failure must discard even two valid samples. */
    fail_read = 2;
    picks(149);
    fail_read = 1;
    picks(149);
    fail_read = -1;
    busy[0] = busy[2] = ~0U;
    picks(149); /* only one valid sample, use power */
    for (int i=0; i<3; i++) xone_mt76_channels[i].power = 0;
    picks(149);
    fail_switch = 2;
    assert(xone_mt76_evaluate_channels(&radio) == -5);
}
"""
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'survey'
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-I', root,
                    '-x', 'c', '-', '-o', exe], input=mock+loop+cases,
                   text=True, check=True)
    subprocess.run([exe], check=True)
