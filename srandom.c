/*
 * srandom - deterministic, high-throughput random number device.
 *
 * The output stream is a pure function of (seed, position).  Default seed
 * is 0; there is no automatic seeding.  Writing to /dev/srandom sets the
 * seed and/or position; reading advances the shared stream.
 *
 * NOT cryptographically secure - reproducible test/simulation workloads
 * only.  See CLAUDE.md for design notes and invariants.
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/version.h>
#include <linux/uaccess.h>          /* For copy_to_user / copy_from_user */
#include <linux/miscdevice.h>       /* For misc_register (the /dev/srandom) device */
#include <linux/proc_fs.h>          /* For /proc filesystem */
#include <linux/seq_file.h>         /* For seq_printf */
#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/cred.h>             /* For current_uid */
#include <linux/string.h>           /* For strcasecmp / memcpy */

#define DRIVER_AUTHOR "Jonathan Senkerik <josenk@jintegrate.co>"
#define DRIVER_DESC   "Deterministic, reproducible, high-speed random number generator."
#define SDEVICE_NAME "srandom"      /* Dev name as it appears in /proc/devices */
#define APP_VERSION "3.0.0"

#define MAX_REQUEST_SIZE  (16u * 1024u * 1024u)  /* Hard cap on a single read() */
#define CHUNK_SIZE        1024                   /* Bytes generated per lock hold */
#define MAX_WRITE_SIZE    128                    /* Max control-write bytes copied to stack */
#define RAW_SEED_MAX      64                     /* Max raw binary seed bytes */
#define MAX_POS_BYTES     (1ULL << 40)           /* Max POSITION accepted (1 TiB) */

/* Debug bitmask: 0x01 connections, 0x02 read, 0x04 write, 0x08 seed/seek.
 * Set at load (insmod debug=N) or at runtime via /sys/module/srandom/parameters/debug */
static int debug = 0;
module_param(debug, int, 0644);
MODULE_PARM_DESC(debug, "Debug bitmask: 0x01=connections 0x02=read 0x04=write 0x08=seed/seek");

#define DBG_CONNECTIONS  0x01
#define DBG_READ         0x02
#define DBG_WRITE        0x04
#define DBG_SEED         0x08

#define srandom_dbg(flag, fmt, ...)                                     \
        do {                                                            \
                if (debug & (flag))                                     \
                        printk(KERN_DEBUG "[srandom] " fmt, ##__VA_ARGS__); \
        } while (0)

/* Device node mode, applied at module load only. */
static unsigned int write_mode = 0664;
module_param(write_mode, uint, 0644);
MODULE_PARM_DESC(write_mode, "Device node mode (default 0664 = owner/group rw, others read)");

#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,12,0)
    #define COPY_TO_USER raw_copy_to_user
    #define COPY_FROM_USER raw_copy_from_user
#else
    #define COPY_TO_USER copy_to_user
    #define COPY_FROM_USER copy_from_user
#endif

/*
 * Copyright (C) 2015 Jonathan Senkerik
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/*
 * The one shared stream; all fields touched only under stream_lock.
 * pending[] holds a partially consumed output word, so "state after
 * reading N bytes" always equals "state after seeking to N".
 */
struct srandom_stream {
        uint64_t wyhash64_x;
        uint64_t lcg_state;
        uint64_t xoroshiro_s[4];
        uint8_t  pending[8];
        uint32_t pending_off;      /* 0..7: next byte of pending[] to emit */
        uint32_t pending_len;      /* 0..8: bytes available in pending[]   */
        uint64_t position;
        uint64_t generated;
        uint64_t seed;
} ____cacheline_aligned;

static DEFINE_MUTEX(stream_lock);
static struct srandom_stream stream;

/*
 * Prototypes
 */
static int device_open(struct inode *, struct file *);
static int device_release(struct inode *, struct file *);
static ssize_t sdevice_read(struct file *, char __user *, size_t, loff_t *);
static ssize_t sdevice_write(struct file *, const char __user *, size_t, loff_t *);
static int proc_read(struct seq_file *m, void *v);
static int proc_open(struct inode *inode, struct file *file);
static int mod_init(void);
static void mod_exit(void);

static inline uint64_t rotl(uint64_t, int);
static uint64_t sm64(uint64_t *);
static uint64_t fold_seed(const uint8_t *, size_t);
static uint64_t le_bytes(const uint8_t *, size_t);
static inline void xoshiro_step(void);
static inline uint64_t xoshiro_next(void);
static inline uint64_t wyhash_next(void);
static inline uint64_t gen_word(void);
static void stream_set(uint64_t seed);
static void stream_seek(uint64_t offset);

/*
 * Global variables are declared as static, so are global within the file.
 */
static struct file_operations sfops = {
        .owner   = THIS_MODULE,
        .open    = device_open,
        .read    = sdevice_read,
        .write   = sdevice_write,
        .release = device_release
};

static struct miscdevice srandom_dev = {
        MISC_DYNAMIC_MINOR,
        "srandom",
        &sfops
};


#if LINUX_VERSION_CODE >= KERNEL_VERSION(5,8,0)
static struct proc_ops proc_fops={
      .proc_open = proc_open,
      .proc_release = single_release,
      .proc_read = seq_read,
      .proc_lseek = seq_lseek
};
#else
static const struct file_operations proc_fops = {
        .owner   = THIS_MODULE,
        .read    = seq_read,
        .open    = proc_open,
        .llseek  = seq_lseek,
        .release = single_release,
};
#endif


/*
 * Global counters
 */
static atomic_t sdevOpenCurrent;
static atomic_t sdevOpenTotal;


/*
 * This function is called when the module is loaded
 */
int mod_init(void)
{
        int ret;

        atomic_set(&sdevOpenCurrent, 0);
        atomic_set(&sdevOpenTotal, 0);

        /* Deterministic start: seed 0. */
        stream_set(0);

        srandom_dev.mode = write_mode;

        if (misc_register(&srandom_dev)) {
                printk(KERN_INFO "[srandom] mod_init /dev/srandom driver registion failed..\n");
                return -ENODEV;
        }
        printk(KERN_INFO "[srandom] mod_init /dev/srandom driver registered..\n");

        if (!proc_create("srandom", 0444, NULL, &proc_fops)) {
                printk(KERN_INFO "[srandom] mod_init /proc/srandom registion failed..\n");
                ret = -ENOMEM;
                goto err_misc;
        }
        printk(KERN_INFO "[srandom] mod_init /proc/srandom registion regisered..\n");

        /* Security banner: the stream is reproducible by design. */
        printk(KERN_INFO "\n");
        printk(KERN_INFO "[srandom] ============================================================\n");
        printk(KERN_INFO "[srandom] v" APP_VERSION " DETERMINISTIC MODE\n");
        printk(KERN_INFO "[srandom] Output is a reproducible function of (seed, position).\n");
        printk(KERN_INFO "[srandom] WARNING: This is NOT suitable for production cryptographic \n");
        printk(KERN_INFO "[srandom] keys, tokens or secrets.  Best for testing, simulations and\n");
        printk(KERN_INFO "[srandom] high-throughput reproducible workloads only.\n");
        printk(KERN_INFO "[srandom] ============================================================\n");
        printk(KERN_INFO "\n");

        printk(KERN_INFO "[srandom] mod_init Module version         : "APP_VERSION" DETERMINISTIC\n");
        printk(KERN_INFO "-----------------------:----------------------\n");
        printk(KERN_INFO "Author                 : Jonathan Senkerik\n");
        printk(KERN_INFO "github                 : https://github.com/josenk/srandom\n");

        return 0;

err_misc:
        misc_deregister(&srandom_dev);
        return ret;
}

/*
 * This function is called when the module is unloaded
 */
void mod_exit(void)
{
        misc_deregister(&srandom_dev);
        remove_proc_entry("srandom", NULL);
        printk(KERN_INFO "[srandom] mod_exit srandom deregistered.\n");
}


/*
 * This function is called when a process tries to open the device file.
 */
static int device_open(struct inode *inode, struct file *file)
{
        atomic_inc(&sdevOpenCurrent);
        atomic_inc(&sdevOpenTotal);

        srandom_dbg(DBG_CONNECTIONS, "device_open  current:%d total:%d\n",
                    atomic_read(&sdevOpenCurrent), atomic_read(&sdevOpenTotal));

        return 0;
}


/*
 * Called when a process closes the device file.
 */
static int device_release(struct inode *inode, struct file *file)
{
        atomic_dec(&sdevOpenCurrent);

        srandom_dbg(DBG_CONNECTIONS, "device_release current:%d\n",
                    atomic_read(&sdevOpenCurrent));

        return 0;
}


/*
 * Read from the shared stream.  *ppos is ignored: every read() continues
 * the stream.  Per output word:
 *   m = lcg_fast();  x = xoshiro256++;  w = wyhash64()
 *   out = rotl(x, m & 63) ^ rotl(w, (m >> 32) & 63)
 */
static ssize_t sdevice_read(struct file *file, char __user *buf,
                            size_t requestedCount, loff_t *ppos)
{
        uint8_t chunk[CHUNK_SIZE];
        size_t done = 0;
        unsigned long not_copied;

        srandom_dbg(DBG_READ, "sdevice_read requestedCount:%zu\n", requestedCount);

        if (requestedCount == 0)
                return 0;

        if (requestedCount > MAX_REQUEST_SIZE)
                requestedCount = MAX_REQUEST_SIZE;

        while (done < requestedCount) {
                size_t n      = min_t(size_t, requestedCount - done, CHUNK_SIZE);
                size_t filled = 0;

                mutex_lock(&stream_lock);

                /* Emit any half-consumed word from a previous read/seek. */
                if (stream.pending_len) {
                        size_t c = min(n, (size_t)stream.pending_len);
                        memcpy(chunk, stream.pending + stream.pending_off, c);
                        stream.pending_off += c;
                        stream.pending_len -= c;
                        filled = c;
                }

                while (filled + 8 <= n) {
                        uint64_t w = gen_word();
                        memcpy(chunk + filled, &w, 8);
                        filled += 8;
                }

                /* Partial trailing word: emit what fits, keep the rest. */
                if (filled < n) {
                        uint64_t w = gen_word();
                        size_t need = n - filled;
                        memcpy(chunk + filled, &w, need);
                        memcpy(stream.pending, ((uint8_t *)&w) + need, 8 - need);
                        stream.pending_off = 0;
                        stream.pending_len = 8 - need;
                        filled = n;
                }

                stream.position += n;
                stream.generated += n;

                mutex_unlock(&stream_lock);

                srandom_dbg(DBG_READ, "chunk done:%zu n:%zu\n", done, n);

                not_copied = COPY_TO_USER(buf + done, chunk, n);
                if (not_copied) {
                        size_t sent = done + (n - not_copied);
                        return sent ? (ssize_t)sent : -EFAULT;
                }

                done += n;
        }

        return (ssize_t)requestedCount;
}


/* ------------------------------------------------------------------------
 * Control-write protocol.  sdevice_write accepts, in order:
 *
 *   1. Bare number (decimal or 0x hex):  "42"  -> seed, position 0.
 *   2. Text commands (case-insensitive, ':' '=' or whitespace separated):
 *        SEED <n> [POSITION|POS <bytes>]   set seed, optionally position
 *        POSITION|POS <bytes>              move position, keep seed
 *        REWIND                            position 0, same seed
 *        STATUS                            no-op; see /proc/srandom
 *      Malformed commands are rejected with -EINVAL.
 *   3. Otherwise: raw binary seed, at most RAW_SEED_MAX bytes.  1-8 bytes
 *      are a little-endian integer; 9-64 are folded with SplitMix64.
 * ---------------------------------------------------------------------- */

static bool is_ws(char c)
{
        return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static bool is_delim(char c)
{
        return is_ws(c) || c == ':' || c == '=';
}

/*
/* Parse a decimal or 0x hex number; wraps modulo 2^64. */
static bool parse_value(const char *t, uint64_t *out)
{
        uint64_t v = 0;
        int base = 10;
        const char *p = t;

        if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
                base = 16;
                p += 2;
        }
        if (!*p)
                return false;
        for (; *p; p++) {
                unsigned int d;
                if (*p >= '0' && *p <= '9')
                        d = *p - '0';
                else if (base == 16 && *p >= 'a' && *p <= 'f')
                        d = *p - 'a' + 10;
                else if (base == 16 && *p >= 'A' && *p <= 'F')
                        d = *p - 'A' + 10;
                else
                        return false;
                v = v * (uint64_t)base + d;
        }
        *out = v;
        return true;
}

/* True if the whole buffer is exactly one bare number. */
static bool parse_bare_number(const char *s, size_t n, uint64_t *out)
{
        char tok[MAX_WRITE_SIZE + 1];
        size_t start = 0, end, i;

        while (start < n && is_ws(s[start]))
                start++;
        end = start;
        while (end < n && !is_ws(s[end]))
                end++;
        for (i = end; i < n; i++)
                if (!is_ws(s[i]))
                        return false;
        if (end == start || (end - start) > sizeof(tok) - 1)
                return false;
        memcpy(tok, s + start, end - start);
        tok[end - start] = '\0';
        return parse_value(tok, out);
}

/*
/* True if every byte is printable ASCII (plus tab/newline/CR from echo). */
static bool all_printable(const char *s, size_t n)
{
        size_t i;
        for (i = 0; i < n; i++) {
                unsigned char c = s[i];
                if ((c < 0x20 || c > 0x7E) && c != '\t' && c != '\n' && c != '\r')
                        return false;
        }
        return true;
}

static ssize_t sdevice_write(struct file *file, const char __user *buf,
                             size_t receivedCount, loff_t *ppos)
{
        char tmp[MAX_WRITE_SIZE + 1];
        uint64_t seed = 0, pos_bytes = 0;
        uid_t uid;

        srandom_dbg(DBG_WRITE, "sdevice_write count:%zu\n", receivedCount);

        if (receivedCount == 0)
                return 0;

        if (receivedCount > MAX_WRITE_SIZE) {
                srandom_dbg(DBG_WRITE, "write too large: %zu (max %d)\n",
                            receivedCount, MAX_WRITE_SIZE);
                return -EINVAL;
        }

        if (COPY_FROM_USER(tmp, buf, receivedCount))
                return -EFAULT;
        tmp[receivedCount] = '\0';

        uid = from_kuid_munged(&init_user_ns, current_uid());

        /* 1. Bare number: "SEED <n>" shorthand. */
        if (parse_bare_number(tmp, receivedCount, &seed)) {
                mutex_lock(&stream_lock);
                stream_set(seed);
                mutex_unlock(&stream_lock);
                pr_info("[srandom] seed set to %llu (0x%llx) by uid %u; position reset to 0\n",
                        seed, seed, uid);
                return (ssize_t)receivedCount;
        }

        /* 3. Binary: raw seed bytes. */
        if (!all_printable(tmp, receivedCount)) {
                if (receivedCount > RAW_SEED_MAX) {
                        srandom_dbg(DBG_WRITE, "raw seed too large: %zu (max %d)\n",
                                    receivedCount, RAW_SEED_MAX);
                        return -EINVAL;
                }
                if (receivedCount <= 8)
                        seed = le_bytes((const uint8_t *)tmp, receivedCount);
                else
                        seed = fold_seed((const uint8_t *)tmp, receivedCount);

                mutex_lock(&stream_lock);
                stream_set(seed);
                mutex_unlock(&stream_lock);
                pr_info("[srandom] raw seed (%zu bytes) set to %llu (0x%llx) by uid %u; position reset to 0\n",
                        receivedCount, seed, seed, uid);
                return (ssize_t)receivedCount;
        }

        /* 2. Printable text: parse the command. */
        {
                char *tok[6];
                int ntok = 0;
                char *p = tmp;

                while (ntok < 6) {
                        while (*p && is_delim(*p))
                                p++;
                        if (!*p)
                                break;
                        tok[ntok++] = p;
                        while (*p && !is_delim(*p))
                                p++;
                        if (*p)
                                *p++ = '\0';
                }

                if (ntok == 0)
                        return -EINVAL;

                /* REWIND: re-expand the current seed, position back to 0. */
                if (!strcasecmp(tok[0], "REWIND")) {
                        mutex_lock(&stream_lock);
                        stream_set(stream.seed);
                        mutex_unlock(&stream_lock);
                        pr_info("[srandom] rewind by uid %u; seed %llu, position reset to 0\n",
                                uid, stream.seed);
                        return (ssize_t)receivedCount;
                }

                /* STATUS: no-op; state is visible in /proc/srandom. */
                if (!strcasecmp(tok[0], "STATUS"))
                        return (ssize_t)receivedCount;

                /* SEED <n> [POSITION <bytes>] */
                if (!strcasecmp(tok[0], "SEED")) {
                        if (ntok < 2 || !parse_value(tok[1], &seed))
                                return -EINVAL;
                        if (ntok >= 3) {
                                if (ntok != 4 ||
                                    (strcasecmp(tok[2], "POS") &&
                                     strcasecmp(tok[2], "POSITION")))
                                        return -EINVAL;
                                if (!parse_value(tok[3], &pos_bytes))
                                        return -EINVAL;
                                if (pos_bytes > MAX_POS_BYTES)
                                        return -EINVAL;
                        }
                        mutex_lock(&stream_lock);
                        stream_set(seed);
                        if (ntok == 4)
                                stream_seek(pos_bytes);
                        mutex_unlock(&stream_lock);
                        if (ntok == 4)
                                pr_info("[srandom] seed %llu (0x%llx), position %llu bytes set by uid %u\n",
                                        seed, seed, pos_bytes, uid);
                        else
                                pr_info("[srandom] seed set to %llu (0x%llx) by uid %u; position reset to 0\n",
                                        seed, seed, uid);
                        return (ssize_t)receivedCount;
                }

                /* POSITION <bytes> / POS <bytes>: keep seed, move position. */
                if (!strcasecmp(tok[0], "POS") || !strcasecmp(tok[0], "POSITION")) {
                        if (ntok != 2 || !parse_value(tok[1], &pos_bytes))
                                return -EINVAL;
                        if (pos_bytes > MAX_POS_BYTES)
                                return -EINVAL;
                        mutex_lock(&stream_lock);
                        stream_seek(pos_bytes);
                        mutex_unlock(&stream_lock);
                        pr_info("[srandom] position set to %llu bytes by uid %u\n",
                                pos_bytes, uid);
                        return (ssize_t)receivedCount;
                }

                srandom_dbg(DBG_WRITE, "unknown command token: %s\n", tok[0]);
                return -EINVAL;
        }
}


/* ------------------------------------------------------------------------
 * Stream core.  All functions below run with stream_lock held.
 * ---------------------------------------------------------------------- */

/* SplitMix64 next-value: seed expansion (documented ABI) and seed folding. */
static uint64_t sm64(uint64_t *state)
{
        uint64_t z = (*state += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
}

/* Fold 9..RAW_SEED_MAX raw bytes into a seed (little-endian words XOR'd, then sm64). */
static uint64_t fold_seed(const uint8_t *p, size_t n)
{
        uint64_t acc = 0;
        size_t i;

        for (i = 0; i < n; i += 8) {
                uint64_t word = 0;
                size_t j;
                for (j = 0; j < 8 && (i + j) < n; j++)
                        word |= (uint64_t)p[i + j] << (8 * j);
                acc ^= word;
                acc = sm64(&acc);
        }
        return acc;
}

/* 1..8 raw bytes as a little-endian integer. */
static uint64_t le_bytes(const uint8_t *p, size_t n)
{
        uint64_t v = 0;
        size_t j;
        for (j = 0; j < n; j++)
                v |= (uint64_t)p[j] << (8 * j);
        return v;
}

/*
 * xoshiro256++ - https://prng.di.unimi.it/
 */
static inline void xoshiro_step(void)
{
        uint64_t *s = stream.xoroshiro_s;
        const uint64_t t = s[1] << 17;

        s[2] ^= s[0];
        s[3] ^= s[1];
        s[1] ^= s[2];
        s[0] ^= s[3];
        s[2] ^= t;
        s[3]  = rotl(s[3], 45);
}

static inline uint64_t xoshiro_next(void)
{
        const uint64_t result = rotl(stream.xoroshiro_s[0] + stream.xoroshiro_s[3], 23)
                                + stream.xoroshiro_s[0];
        xoshiro_step();
        return result;
}

/*
 * wyhash64 - https://lemire.me/blog/2019/03/19/the-fastest-conventional-
 * random-number-generator-that-can-pass-big-crush/
 */
static inline uint64_t wyhash_next(void)
{
        __uint128_t tmp;
        uint64_t m1, m2;

        stream.wyhash64_x += 0x60bee2bee120fc15ULL;

        tmp = (__uint128_t)stream.wyhash64_x * 0xa3b195354a39b70dULL;
        m1  = (uint64_t)(tmp >> 64) ^ (uint64_t)tmp;
        tmp = (__uint128_t)m1 * 0x1b03738712fad5c9ULL;
        m2  = (uint64_t)(tmp >> 64) ^ (uint64_t)tmp;
        return m2;
}

/* One output word; the LCG bits only pick rotation amounts, never in output. */
static inline uint64_t gen_word(void)
{
        uint64_t m = stream.lcg_state =
                stream.lcg_state * 6364136223846793005ULL + 1442695040888963407ULL;
        uint64_t x = xoshiro_next();
        uint64_t w = wyhash_next();

        return rotl(x, m & 63) ^ rotl(w, (m >> 32) & 63);
}

/*
/*
 * Expand a 64-bit seed into all generator state (SplitMix64, documented
 * ABI) and reset the position to 0.  All-zero xoshiro state is guarded.
 */
static void stream_set(uint64_t seed)
{
        uint64_t sm = seed;
        int i;

        for (i = 0; i < 4; i++)
                stream.xoroshiro_s[i] = sm64(&sm);
        stream.wyhash64_x = sm64(&sm);
        stream.lcg_state  = sm64(&sm);

        if (!stream.xoroshiro_s[0] && !stream.xoroshiro_s[1] &&
            !stream.xoroshiro_s[2] && !stream.xoroshiro_s[3])
                stream.xoroshiro_s[0] = 0x9E3779B97F4A7C15ULL;

        stream.position    = 0;
        stream.pending_off = 0;
        stream.pending_len = 0;
        stream.seed        = seed;
}

/*
 * Move the stream to absolute byte offset.  The state is re-expanded from
 * the seed first, because the generators can only step forward — this keeps
 * the seek absolute and the state in sync with position.  Cost ~0.12 s/GiB.
 */
static void stream_seek(uint64_t offset)
{
        uint64_t words = offset >> 3;
        uint32_t rem   = (uint32_t)(offset & 7);
        uint64_t i;

        /* Re-expand from the current seed so the step count below is
         * measured from byte 0, making offset an absolute position. */
        stream_set(stream.seed);

        for (i = 0; i < words; i++) {
                stream.lcg_state =
                        stream.lcg_state * 6364136223846793005ULL
                        + 1442695040888963407ULL;
                xoshiro_step();
                stream.wyhash64_x += 0x60bee2bee120fc15ULL;
        }

        stream.pending_off = 0;
        stream.pending_len = 0;

        if (rem) {
                uint64_t w = gen_word();
                memcpy(stream.pending, ((uint8_t *)&w) + rem, 8 - rem);
                stream.pending_len = 8 - rem;
        }

        stream.position = offset;
}

/*
 * 0-safe rotate: `(-k) & 63` is defined for all k, unlike `>> (64 - k)`.
 */
static inline uint64_t rotl(const uint64_t x, int k)
{
        return (x << (k & 63)) | (x >> ((-k) & 63));
}


/*
 * This function is called when reading /proc/srandom
 */
int proc_read(struct seq_file *m, void *v)
{
        uint64_t seed, position, generated;

        mutex_lock(&stream_lock);
        seed      = stream.seed;
        position  = stream.position;
        generated = stream.generated;
        mutex_unlock(&stream_lock);

        seq_printf(m, "-----------------------:----------------------\n");
        seq_printf(m, "Device                 : /dev/"SDEVICE_NAME"\n");
        seq_printf(m, "Module version         : "APP_VERSION" DETERMINISTIC (UHS XorShift)\n");
        seq_printf(m, "SEED                   : %llu (0x%llx)\n",
                   (unsigned long long)seed, (unsigned long long)seed);
        seq_printf(m, "POSITION               : %llu\n",
                   (unsigned long long)position);
        seq_printf(m, "Current open count     : %d\n", atomic_read(&sdevOpenCurrent));
        seq_printf(m, "Total open count       : %d\n", atomic_read(&sdevOpenTotal));
        seq_printf(m, "Total bytes            : %llu\n",
                   (unsigned long long)generated);
        seq_printf(m, "-----------------------:----------------------\n");
        seq_printf(m, "Author                 : Jonathan Senkerik\n");
        seq_printf(m, "github                 : https://github.com/josenk/srandom\n");
        return 0;
}


int proc_open(struct inode *inode, struct  file *file)
{
        return single_open(file, proc_read, NULL);
}


module_init(mod_init);
module_exit(mod_exit);


/*
 *  Module license information
 */
MODULE_LICENSE("GPL");
MODULE_AUTHOR(DRIVER_AUTHOR);
MODULE_DESCRIPTION(DRIVER_DESC);
