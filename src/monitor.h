#ifndef __MONITOR_H
#define __MONITOR_H

#include <stdio.h>
#include <perf/core.h>
#include <perf/cpumap.h>
#include <perf/threadmap.h>
#include <perf/evlist.h>
#include <perf/evsel.h>
#include <perf/mmap.h>
#include <perf/event.h>
#include <internal/evsel.h>
#include <parse-options.h>
#include <tep.h>
#include <timer.h>
#include <limits.h>
#include <signal.h>
#include <localtime.h>
#include <linux/list.h>
#include <linux/epoll.h>
#include <linux/zalloc.h>
#include <linux/time64.h>
#include <linux/refcount.h>
#include <linux/min_heap.h>
#include "bindings.h"
#include "include/linux/types.h"

/* perf sample has 16 bits size limit */
#define PERF_SAMPLE_MAX_SIZE (1 << 16)

#define START_OF_KERNEL 0xffff000000000000UL

#define __ctor __attribute__((constructor))

struct monitor;
struct prof_dev;

void monitor_register(struct monitor *m);
struct monitor * monitor_find(const char *name);
struct monitor *monitor_next(struct monitor *m);
int prof_dev_oncpu(struct prof_dev *dev);

int main_epoll_add(int fd, unsigned int events, void *ptr, handle_event handle);
int main_epoll_del(int fd);
/* Parse a time string with optional s/ms/us/ns suffix into nanoseconds. */
unsigned long nsparse(const char *ptr, char **retptr);

void help(void);

int get_present_cpus(void);
char *time_str(char *buf, size_t size);
void print_time(FILE *fp);
int get_tsc_khz(void);

#ifndef KERNEL_VERSION
#define KERNEL_VERSION(a, b, c) (((a) << 16) + ((b) << 8) + ((c) > 255 ? 255 : (c)))
#endif
int kernel_release(void);
/* The process (Tgid) of thread @tid, from /proc; -1 if gone. */
int get_tgid(int tid);


#define X86_VENDOR_INTEL    0
#define X86_VENDOR_AMD      1
#define X86_VENDOR_HYGON    2
#define ARM64_VENDER        3
struct cpuinfo {
    int vendor;
    int family;
    int model;
    int stepping;
};
int get_cpuinfo(struct cpuinfo *info);
static inline int get_cpu_vendor(void) {
    return get_cpuinfo(NULL);
};
int in_guest(void);
void sysctl_bpf_jit_kallsyms(bool enable);
int callchain_flags(struct prof_dev *dev, int default_flags);
int exclude_callchain_user(struct prof_dev *dev, int dflt_flags);
int exclude_callchain_kernel(struct prof_dev *dev, int dflt_flags);

void print_lost_fn(struct prof_dev *dev, union perf_event *event, int cpu, int tid);

int perf_event_process_record(struct prof_dev *dev, union perf_event *event, int cpu, int tid, bool writable, bool converted);


#define PROFILER_REGISTER_NAME(p, name) \
__ctor static void __monitor_register_##name(void) \
{ \
    monitor_register(p); \
}
#define PROFILER_REGISTER(p) PROFILER_REGISTER_NAME((&p), p)
#define MONITOR_REGISTER(m)  PROFILER_REGISTER(m)

#define PROGRAME "perf-prof"

#define VERBOSE_NOTICE 1 // -v
#define VERBOSE_EVENT  2 // -vv
#define VERBOSE_ALL    3 // -vvv


#define MAX_SLOTS 26
struct hist {
    unsigned int slots[MAX_SLOTS];
};

struct workload {
    int cork_fd;
    pid_t pid;
};

struct env {
    int trigger_freq;
    char *cpumask;
    int interval;
    int freq;
    long exit_n;
    char *pids;
    char *tids;
    char *cgroups;
    char *event;
    char **events;
    int nr_events;
    char *filter;
    char *key;
    char *impl;
    char *output;
    char *output2;
    char *prio_map;
    int watermark;
    bool watermark_set;
    bool inherit;
    bool interruptible, interruptible_set;
    bool uninterruptible;
    bool only_print_greater_than;
    unsigned long greater_than; // unit: ns, percent
    unsigned long lower_than; // unit: ns
    unsigned long threshold; // unit: ns
    bool callchain;
    int mmap_pages;
    bool exclude_user;
    bool exclude_kernel;
    bool exclude_guest;
    bool exclude_host;
    bool user_callchain, user_callchain_set;
    int dwarf_record_size;
    bool kernel_callchain, kernel_callchain_set;
    bool python_callchain;
    // ebpf
    bool irqs_disabled_set, tif_need_resched_set, exclude_pid_set;
    bool nr_running_min_set, nr_running_max_set, sched_policy_set;
    int  irqs_disabled;
    int  tif_need_resched;
    int  exclude_pid;
    int  nr_running_min;
    int  nr_running_max;
    int  sched_policy;
    // ebpf end
    char *tp_alloc;
    char *tp_free;
    char *symbols;
    char *flame_graph;
    char *heatmap;
    bool syscalls;
    bool perins;
    bool test;
    bool detail;
    // detail_arg
        unsigned long before_event1;// unit: ns
        unsigned long after_event2; // unit: ns
        unsigned long hide_than;  // unit: ns
        bool samecpu;
        bool samepid;
        bool sametid;
        bool samekey;
        bool same1, same2;
    char *device;
    int ldlat;
    bool overwrite;
    unsigned long sample_period;
    bool only_comm;
    bool cycle;
    bool monotonic;
    bool tsc;
    char *kvmclock;
    u64  clock_offset;
    int usage_self;
    bool using_ptrace;
    bool comm;
    bool json;

    /* kcore profiler */
    bool string;
    int bytes;

    /* performance evaluation */
    int sampling_limit;
    char *perfeval_cpus;
    char *perfeval_pids;

    /* agg */
    int limit;

    /* sql */
    char *query;
    bool verify;

    /* workload */
    struct workload workload;

    /* kvmmmu */
    bool spte;
    bool mmio;

    /* order */
    bool order;

    /* help */
    struct monitor *help_monitor;

    int verbose;
};

struct env *clone_env(struct env *p);

struct help_ctx {
    int nr_list;
    struct tp_list **tp_list;
    struct env *env;
};

enum profdev_flush;

enum {
    OMIT_TIMESTAMP = 1,
    OMIT_CALLCHAIN = 2,
};

// The lost_end of an open lost range, see monitor::lost().
#define LOST_END_OPEN ULLONG_MAX

typedef struct monitor {
    struct monitor *next;
    const char *name;
    const char **desc;
    const char **argv;
    const char *compgen;
    int pages;
    bool order; // default enable order

    void (*help)(struct help_ctx *ctx);

    int (*argc_init)(int argc, char *argv[]);

    int (*init)(struct prof_dev *dev);
    int (*reinit)(struct prof_dev *dev, int err);
    int (*filter)(struct prof_dev *dev);
    void (*enabled)(struct prof_dev *dev);
    void (*deinit)(struct prof_dev *dev);
    void (*flush)(struct prof_dev *dev, enum profdev_flush how);
    void (*hangup)(struct prof_dev *dev);
    void (*sigusr)(struct prof_dev *dev, int signum);
    void (*print_dev)(struct prof_dev *dev, int indent);
    void (*interval)(struct prof_dev *dev);

    /*
     * A thread was added or removed; update profiler-side filters.
     * add_thread() replaces perf_evlist__add_thread(); the profiler calls it
     * when the thread needs events of its own.
     * del_thread() does not replace perf_evlist__del_thread(), it is only
     * notified: it runs once the thread is gone from the evlist, after
     * prof_dev_del_thread() and the EPOLLHUP of its fds, whichever came
     * first, with every event of it read.
     */
    int (*add_thread)(struct prof_dev *dev, pid_t pid);
    int (*del_thread)(struct prof_dev *dev, pid_t pid);

    // fixup `struct perf_sample_pos'.
    // Used by bpf profiler to allow getting pid, time, cpu from PERF_SAMPLE_RAW.
    void (*fix_sample_pos)(struct prof_dev *dev);

    // Profiler minimum event time. return evclock_t.
    u64 (*minevtime)(struct prof_dev *dev);

    // return 0:continue; 1:break;
    int (*read)(struct prof_dev *dev, struct perf_evsel *evsel, struct perf_counts_values *count, int cpu, int tid);

    /* PERF_RECORD_* */

    //PERF_RECORD_MMAP             = 1,
    //PERF_RECORD_MMAP2            = 10,
    void (*mmap)(struct prof_dev *dev, union perf_event *event, int cpu, int tid);
    void (*mmap2)(struct prof_dev *dev, union perf_event *event, int cpu, int tid);

    //PERF_RECORD_LOST             = 2,
    // lost_start: evclock_t, lost_end: evclock_t.
    // lost_end == LOST_END_OPEN: the lost range opens at lost_start, not known
    // yet whether a lost follows, event->lost.lost is 0. The events after
    // lost_start are unsafe until a later lost() of the same cpu and tid
    // closes it: lost_end is known, event->lost.lost may still be 0.
    void (*lost)(struct prof_dev *dev, union perf_event *event, int cpu, int tid, u64 lost_start, u64 lost_end);

    //PERF_RECORD_COMM             = 3,
    void (*comm)(struct prof_dev *dev, union perf_event *event, int cpu, int tid);

    //PERF_RECORD_EXIT             = 4,
    void (*exit)(struct prof_dev *dev, union perf_event *event, int cpu, int tid);

    //PERF_RECORD_THROTTLE         = 5,
    //PERF_RECORD_UNTHROTTLE       = 6,
    void (*throttle)(struct prof_dev *dev, union perf_event *event, int cpu, int tid);
    void (*unthrottle)(struct prof_dev *dev, union perf_event *event, int cpu, int tid);

    //PERF_RECORD_FORK             = 7,
    void (*fork)(struct prof_dev *dev, union perf_event *event, int cpu, int tid);

    //PERF_RECORD_SAMPLE           = 9,
    // userspace ftrace filter: return >0: sample; <=0: drop.
    long (*ftrace_filter)(struct prof_dev *dev, union perf_event *event, int cpu, int tid);
    void (*print_event)(struct prof_dev *dev, union perf_event *event, int cpu, int tid, int flags);
    void (*sample)(struct prof_dev *dev, union perf_event *event, int cpu, int tid);

    //PERF_RECORD_SWITCH           = 14,
    //PERF_RECORD_SWITCH_CPU_WIDE  = 15,
    void (*context_switch)(struct prof_dev *dev, union perf_event *event, int cpu, int tid);
    void (*context_switch_cpu)(struct prof_dev *dev, union perf_event *event, int cpu, int tid);

    //PERF_RECORD_NAMESPACES       = 16,
    void (*namespaces)(struct prof_dev *dev, union perf_event *event, int cpu, int tid);

    //PERF_RECORD_KSYMBOL          = 17,
    void (*ksymbol)(struct prof_dev *dev, union perf_event *event, int cpu, int tid);

    //PERF_RECORD_BPF_EVENT        = 18,
    void (*bpf_event)(struct prof_dev *dev, union perf_event *event, int cpu, int tid);

    //PERF_RECORD_CGROUP           = 19,
    void (*cgroup)(struct prof_dev *dev, union perf_event *event, int cpu, int tid);

    //PERF_RECORD_TEXT_POKE        = 20,
    void (*text_poke)(struct prof_dev *dev, union perf_event *event, int cpu, int tid);
} profiler;

enum prof_dev_state {
    PROF_DEV_STATE_EXIT      = -2,
    PROF_DEV_STATE_OFF       = -1,
    PROF_DEV_STATE_INACTIVE  =  0,
    PROF_DEV_STATE_ACTIVE    =  1,
};

enum prof_dev_type {
    PROF_DEV_TYPE_NORMAL     = 0,
    PROF_DEV_TYPE_SERVICE    = 1,
};

enum profdev_flush {
    PROF_DEV_FLUSH_NORMAL,
    PROF_DEV_FLUSH_FINAL,
};

enum perfclock_convert_to {
    CONVERT_NONE,
    CONVERT_TO_TSC,
    CONVERT_TO_KVMCLOCK,
    CONVERT_ADD_OFFSET,
};

typedef u64 perfclock_t; // The clock used when the kernel samples events. PERF_SAMPLE_TIME.
typedef u64 tsc_t; // convert perfclock to tsc
typedef u64 kvmclock_t; // convert perfclock to kvmclock
typedef u64 heapclock_t; // heap sort time
typedef union {
    u64 clock;
    perfclock_t perfclock; // ns
    tsc_t tsc; // tsc
    kvmclock_t kvmclock; // ns
} evclock_t; // perf_event clock, after conversion.
typedef u64 real_ns_t; // real ns unit.

/*
 * Profiler device
 * Contains sampling ringbuffer, environment, timer, profiler-specific memory, convert, order, etc.
**/
struct prof_dev {
    profiler *prof;
    struct list_head dev_link;
    struct perf_cpu_map *cpus;
    struct perf_thread_map *threads;
    struct perf_evlist *evlist;
    struct timer timer;  // interval
    struct env *env;
    void *private;
    /*
     * @dev_users: The number of users using prof_dev.
     *
     * Use prof_dev_use()/prof_dev_unuse() to modify. When this drops to 0, we close prof_dev
     * (which will disable it) and also release a reference on @refcount (which may then free
     * the &struct prof_dev if @refcount also drops to 0).
     */
    int dev_users;
    /*
     * @refcount: The number of references to &struct prof_dev (@dev_users count as 1).
     *
     * Use prof_dev_get()/prof_dev_put() to modify. When this drops to 0, we call prof->deinit()
     * to free profiler-specific memory and free the &struct prof_dev.
     */
    int refcount;
    enum prof_dev_type type;
    enum prof_dev_state state; // It can be set off and active again by calling prof_dev_enable.
    bool inflush, inclose;
    int pages;
    int nr_pollfd; // poll fds keeping the device alive, see prof_dev_pollfd_counts()
    bool ftrace_filter;
    struct prof_dev_replace *replace; // an evsel being replaced, see prof_dev_replace_evsel()
    struct prof_dev_replace_stat {
        u64 replaced; // evsels replaced
        u64 dups;     // records of the old evsel dropped, the new one wrote them
        u64 kept;     // duplicates kept: the old evsel wrote first
    } replace_stat;
    bool clone; // prof_dev is cloned
    bool silent; // Silent device, no output.
    // | title                        | detail                                                                       |
    // | 2023-11-28 09:32:36.901715 G |           bash 197260 [000] 751890.944308: page-fault: addr 00007fb3c89d6170 |
    bool print_title;
    int max_read_size;
    struct perf_counts_values *values;
    long sampled_events;
    u64 lost_events;
    u64 lost_print_time;
    struct perf_sample_pos {
        u64 sample_type;
        // Starting from event->sample.array, not include perf_event_header.
        short tid_pos, time_pos, id_pos, cpu_pos, read_pos, callchain_pos;
    } pos;
    struct perf_sample_time_ctx { // PERF_SAMPLE_TIME
        evclock_t last_evtime; // ns, tsc, ...
        evclock_t enabled_after; // ns, tsc, ...
        // Wall clock conversion of events.
        real_ns_t base_evtime; // base event time
        struct timespec base_timespec; // base real (i.e., wall-clock) time
        struct timer base_timer; // Periodically synchronize base_evtime and base_timespec.
    } time_ctx;
    struct perf_event_convert {
        enum perfclock_convert_to need_conv;
        bool need_fixed;
        struct perf_tsc_conversion tsc_conv;
        struct perf_tsc_conversion tsc_conv_fixed; // tsc_to_fixed_perfclock()
        struct vcpu_info *vcpu; // kvmclock_conv
        char *event_copy; //[PERF_SAMPLE_MAX_SIZE];
    } convert;
    struct order_ctx {
        DEFINE_MIN_HEAP(void *, heapsort) heapsort;
        struct list_head heap_event_list; // link all heap_event
        int heap_size, nr_mmaps, nr_streams;
        int nr_removed; // heap events removed during the heap sort, freed by order_reap()
        void **data; // used in heapsort;
        struct perf_mmap *drain_map;
        u64 drain_end;
        u64 wakeup_watermark;
        heapclock_t prev_lost_time;
        heapclock_t heap_popped_time;
        int heap_popped_cpu;
        int heap_popped_tid;
        u8 break_reason; // enum order_break_reason
        bool enabled;
        bool inprocess;
        // stat
        u64 nr_unordered_events;
        u64 nr_fixed_events; // Fixed out-of-order events.
        u64 nr_lost;
        u64 nr_maybe_lost;
        u64 nr_maybe_lost_pause;
        u64 maybe_lost_pause_time; // ns
        u64 nr_lost_open; // Lost ranges opened by a drain.
        u64 nr_stream_pause;
        u64 stream_pause_time;
    } order;
    struct tty_ctx {
        bool istty;
        bool shared;
        int row; // TIOCGWINSZ
        int col; // TIOCGWINSZ
    } tty;
    struct prof_dev_links {
        /*
         * profiler[/option/ATTR/ATTR/.../] opens the device as a child prof_dev.
         * Will be linked to the parent device.
         * The child prof_dev is in the PROF_DEV_STATE_OFF state by default. It
         * will enter the PROF_DEV_STATE_ACTIVE state after the parent prof_dev
         * is enabled.
         */
        struct prof_dev *parent;
        struct list_head child_list;
        struct list_head link_to_parent;

        struct prof_dev *pystack;
    } links;
    struct perf_event_forward_to {
        struct prof_dev *target;
        struct list_head source_list;
        struct list_head link_to_target;
        struct perf_record_dev *event_dev; // PERF_SAMPLE_MAX_SIZE
    } forward;
    struct performance_evaluation { // env->sampling_limit
        struct hlist_head *hashmap; // cpu/tid => samples
        short mem_pos;
        int nr_ins;
        u64 matched_events;
        u64 sampled_events;
    } perfeval[2]; // 0: cpu; 1: tid;
    struct list_head ptrace_list;  // link &struct pid_link_dev
    struct list_head enable_hooks;  // struct prof_dev_hook, run after the evlist is enabled
    struct list_head disable_hooks; // struct prof_dev_hook, run before the evlist is disabled
};

extern struct list_head prof_dev_list;

void prof_dev_close(struct prof_dev *dev);

struct prof_dev *prof_dev_get(struct prof_dev *dev);
bool prof_dev_put(struct prof_dev *dev);
static inline bool prof_dev_use(struct prof_dev *dev)
{
    if (dev->dev_users == 0 && !prof_dev_get(dev))
        return false;
    dev->dev_users ++;
    return true;
}
static inline bool prof_dev_unuse(struct prof_dev *dev)
{
    if (dev->dev_users > 0 &&
      --dev->dev_users == 0) {
        if (!prof_dev_put(dev))
            prof_dev_close(dev);
        return true;
    }
    return false;
}

/**
 * for_each_dev_get - continue prof_dev iteration safe against multiple removals
 * @dev:    the prof_dev* to use as a loop cursor.
 * @tmp:    another prof_dev* to use as temporary storage
 * @head:   the head for your list.
 * @member: the name of the list_head within the struct.
 *
 * Iterate over list of prof_dev, continuing after current point, get its reference count,
 * and multiple prof_devs before and after it can be safely removed.
 *
 * To break the loop, call prof_dev_put(dev).
 */
#define for_each_dev_get(dev, tmp, head, member) \
    for (tmp = list_first_entry(head, typeof(*dev), member), dev = NULL; \
         &tmp->member != (head) && (dev = prof_dev_get(tmp)); \
         tmp = list_next_entry(tmp, member), prof_dev_put(dev), dev = NULL)

#define for_each_child_dev_get(dev, tmp, parent) \
    for_each_dev_get(dev, tmp, &parent->links.child_list, links.link_to_parent)

#define for_each_child_dev_safe(dev, next, parent) \
    if (!list_empty(&parent->links.child_list)) \
        list_for_each_entry_safe(dev, next, &parent->links.child_list, links.link_to_parent)

#define for_each_source_dev_get(dev, tmp, target) \
    for_each_dev_get(dev, tmp, &target->forward.source_list, forward.link_to_target)

struct prof_dev *prof_dev_open_cpu_thread_map(profiler *prof, struct env *env,
                 struct perf_cpu_map *cpu_map, struct perf_thread_map *thread_map, struct prof_dev *parent);
struct prof_dev *prof_dev_open(profiler *prof, struct env *env);
struct prof_dev *prof_dev_clone(struct prof_dev *parent,
                 struct perf_cpu_map *cpu_map, struct perf_thread_map *thread_map);
int prof_dev_enable(struct prof_dev *dev);
int prof_dev_disable(struct prof_dev *dev);
int prof_dev_forward(struct prof_dev *dev, struct prof_dev *target);
void prof_dev_flush(struct prof_dev *dev, enum profdev_flush how);
void prof_dev_print_time(struct prof_dev *dev, u64 evtime, FILE *fp);
void prof_dev_print_event(struct prof_dev *dev, union perf_event *event, int cpu, int tid, int flags);
int prof_dev_reopen_output(struct prof_dev *dev);

/*
 * Profiler callbacks say where an event came from as a (cpu, tid) pair, taken
 * from the binding of the ring buffer it was read from. Exactly one of the two
 * is valid: an event out of a cpu-bound ring buffer has no thread of its own
 * (tid == -1), and one out of a thread-bound ring buffer has no cpu
 * (cpu == -1).
 *
 * Profiler state is keyed by the binding, not by an evlist/mmap array index.
 */
int prof_dev_add_thread(struct prof_dev *dev, pid_t pid);
int prof_dev_del_thread(struct prof_dev *dev, pid_t pid);
int prof_dev_replace_evsel(struct prof_dev *dev, struct perf_evsel *old, struct perf_evsel *new);
int prof_dev_replace_filter(struct prof_dev *dev, struct perf_evsel **evsel, const char *filter);
/* Drain the ring buffer @evsel writes into (main thread). */
void prof_dev_drain_evsel(struct prof_dev *dev, struct perf_evsel *evsel);
/*
 * Remove @evsel from @dev and close/delete it (main thread). May close @dev
 * through the nr_pollfd rule, and free the bpf_event behind @evsel.
 */
void prof_dev_close_evsel(struct prof_dev *dev, struct perf_evsel *evsel);

/*
 * A hook of a device. Enable hooks run in prof_dev_enable() after the evlist
 * is enabled (and prof->enabled() returned) while the device is still active;
 * disable hooks run in prof_dev_disable() before the evlist is disabled. The
 * hook is embedded in the object that owns the callback, which finds itself
 * with container_of() on @hook.
 */
struct prof_dev_hook {
    struct list_head node;
    void (*fn)(struct prof_dev_hook *hook);
};

/*
 * The final prof_dev refers to the device that finally handles the event and will no
 * longer forward the event.
 */
static inline bool prof_dev_is_final(struct prof_dev *dev) {return !dev->forward.target;}
static inline struct prof_dev *prof_dev_is_cloned(struct prof_dev *dev)
{
    return dev->clone ? dev->links.parent : NULL;
}
static inline bool prof_dev_has_parent(struct prof_dev *dev)
{
    return !!dev->links.parent;
}
static inline bool prof_dev_at_top(struct prof_dev *dev)
{
    return !dev->links.parent || (!dev->clone && !dev->forward.target);
}
static inline struct prof_dev *prof_dev_top_cloned(struct prof_dev *dev)
{
    while (dev->clone)
        dev = dev->links.parent;
    return dev;
}
static inline bool prof_dev_enabled(struct prof_dev *dev)
{
    return dev->state == PROF_DEV_STATE_ACTIVE;
}

/**
 * perf_event_dup - deep copy a perf event
 * @event: the event to duplicate
 *
 * For PERF_RECORD_DEV events, this creates a self-contained copy where
 * event_dev->event points to the embedded data (event_dev + 1), rather than
 * external memory.
 *
 * The duplicated event is independent of the source device and can be safely
 * stored and freed later without holding source device reference.
 *
 * Note: The duplicated event retains event_dev->dev pointer to the source
 * device. Callers must ensure all duplicated events are freed before the
 * source device is released. The source device's release is controlled by
 * prof_dev_unuse() in tp_list_free(), which is called in profiler's deinit().
 * Profilers must free all duplicated events before tp_list_free() is called.
 *
 * Returns: newly allocated event, or NULL on failure.
 */
static inline union perf_event *perf_event_dup(union perf_event *event)
{
    if (unlikely(event->header.type == PERF_RECORD_DEV)) {
        struct perf_record_dev *event_dev = (void *)event;
        /* event not yet copied to event_dev+1, need deep copy */
        if (likely((void *)event_dev->event != (void *)(event_dev + 1))) {
            union perf_event *new_event = malloc(sizeof(*event_dev) + event_dev->event->header.size);
            if (new_event) {
                memcpy(new_event, event_dev, sizeof(*event_dev));
                event_dev = (void *)new_event;
                memcpy((void *)(event_dev + 1), event_dev->event, event_dev->event->header.size);
                event_dev->event = (void *)(event_dev + 1);
            }
            return new_event;
        }
        /* event already copied, just memdup the whole thing */
    }
    return memdup(event, event->header.size);
}

static inline const char *prof_dev_state(struct prof_dev *dev)
{
    switch (dev->state) {
        case PROF_DEV_STATE_EXIT: return "exit";
        case PROF_DEV_STATE_OFF: return "off";
        case PROF_DEV_STATE_INACTIVE: return "inactive";
        case PROF_DEV_STATE_ACTIVE: return "active";
        default: return NULL;
    }
}

#define dev_printf(fmt, ...) printf("%*s" fmt, indent, "", ## __VA_ARGS__)

struct env *parse_string_options(char *str);

perfclock_t prof_dev_list_minevtime(void);


#define PROFILER_DESC(name, arg, ...) \
    {PROGRAME " " name " " arg, "", __VA_ARGS__, NULL}
#define PROFILER_ARGV(name, ...) \
    {PROGRAME, "-h", __VA_ARGS__, NULL}
#define PROFILER_ARGV_OPTION \
    "OPTION:", \
    "cpus", "pids", "tids", "cgroups", "watermark", \
    "interval", "output", "order", "mmap-pages", "exit-N", "tsc", "kvmclock", "clock-offset", "monotonic", \
    "usage-self", "sampling-limit", "perfeval-cpus", "perfeval-pids", "version", "verbose", "quiet", "help", "ptrace"
#define PROFILER_ARGV_FILTER \
    "FILTER OPTION:", \
    "exclude-host", "exclude-guest", "exclude-user", "exclude-kernel", "python-callchain", \
    "user-callchain", "kernel-callchain", \
    "irqs_disabled", "tif_need_resched", "exclude_pid", "nr_running_min", "nr_running_max", "sched_policy"
#define PROFILER_ARGV_CALLCHAIN_FILTER \
        "FILTER OPTION:", "user-callchain", "kernel-callchain", "python-callchain"
#define PROFILER_ARGV_PROFILER \
    "PROFILER OPTION:" \

/* The help of -e: the syntax of EVENT, then "  ATTR:\n" and the ATTRs of each profiler, then EVENT_HELP_EXPR. */
#define EVENT_HELP \
    "Event selector. use '"PROGRAME" list' to list available tp and bpf events.\n"  \
    "  EVENT,EVENT,...\n"                                                           \
    "  EVENT: sys:name[/filter/ATTR/ATTR/.../]\n"                                   \
    "         profiler[/option/ATTR/ATTR/.../]\n"                                   \
    "         kprobe[:module]:fn[+off][/filter/ATTR/ATTR/.../]\n"                   \
    "         kprobe:0xADDR[/filter/ATTR/ATTR/.../]\n"                              \
    "         kretprobe[:module]:fn[/filter/ATTR/ATTR/.../]\n"                      \
    "         kretprobe:0xADDR[/filter/ATTR/ATTR/.../]\n"                           \
    "         uprobe:BINARY:fn[+off][/filter/ATTR/ATTR/.../]\n"                     \
    "         uprobe:BINARY:offset[/filter/ATTR/ATTR/.../]\n"                       \
    "         uretprobe:BINARY:fn[/filter/ATTR/ATTR/.../]\n"                        \
    "         uretprobe:BINARY:offset[/filter/ATTR/ATTR/.../]\n"                    \
    "         bpf:name[/EXPR/ATTR/ATTR/.../]\n"                                     \
    "  filter: trace events filter\n"                                               \
    "  EXPR of bpf:name: filter in the kernel, a C expression of its fields\n"
#define EVENT_HELP_EXPR \
    "  EXPR:\n"                                                                     \
    "      C expression. See `"PROGRAME" expr -h` for more information."

// order.c
int order_init(struct prof_dev *dev);
void order_deinit(struct prof_dev *dev);
int order_together(struct prof_dev *main_dev, struct prof_dev *dev);
typedef union perf_event *read_event(void *stream, bool init, int *cpu, int *tid, bool *writable, bool *converted);
int order_register(struct prof_dev *dev, read_event *read_event, void *stream);
void order_unregister(struct prof_dev *dev, void *stream);
int order_mmap_add(struct prof_dev *dev, struct perf_mmap *map);
void order_mmap_del(struct prof_dev *dev, struct perf_mmap *map);
bool order_drain(struct prof_dev *dev, struct perf_mmap *map, u64 end);
/* The maximum size of one sample record (excluding the perf_event_header). */
int perf_sample_max_size(struct perf_evsel *evsel);
void order_process(struct prof_dev *dev, struct perf_mmap *target_map, perfclock_t target_tm);
static inline void order_mmap(struct prof_dev *dev, struct perf_mmap *map) { order_process(dev, map, 0); }
static inline void order_stream(struct prof_dev *dev) { order_process(dev, NULL, 0); }
static inline void order_to(struct prof_dev *dev, perfclock_t time) { order_process(dev, NULL, time); }
static inline struct prof_dev *order_main_dev(struct prof_dev *dev) {
    struct prof_dev *main_dev;
    /*
     * All perf_mmap and stream events will be gathered into main_dev and
     * heap-sorted together.
     */
    do {
        main_dev = dev;
        dev = dev->links.parent;
    } while(dev && dev->order.enabled);
    return main_dev;
}
static inline bool using_order(struct prof_dev *dev) {
    return dev->env->order || dev->prof->order || dev->order.enabled;
}
enum order_break_reason {
    ORDER_BREAK_NONE,
    ORDER_BREAK_EMPTY,
    ORDER_BREAK_LOST_WAIT,
    ORDER_BREAK_TARGET_MAP,
    ORDER_BREAK_TARGET_TIME,
    ORDER_BREAK_STREAM_STOP,
};
u64 heapclock_to_perfclock(struct prof_dev *dev, heapclock_t time);
void reduce_wakeup_times(struct prof_dev *dev, struct perf_event_attr *attr);
void prof_dev_env2attr(struct prof_dev *dev, struct perf_event_attr *attr);


//help.c
void common_help(struct help_ctx *ctx, bool enabled, bool cpus, bool pids, bool interval, bool order, bool pages, bool verbose);

#include <filter/filter.h>


//convert.c
u64 rdtsc(void);
evclock_t perfclock_to_evclock(struct prof_dev *dev, perfclock_t time);
perfclock_t evclock_to_perfclock(struct prof_dev *dev, evclock_t time);
real_ns_t evclock_to_real_ns(struct prof_dev *dev, evclock_t time);
u64 evclock_to_realtime_ns(struct prof_dev *dev, evclock_t evtime);
int perf_sample_forward_init(struct prof_dev *dev);
int perf_sample_time_init(struct prof_dev *dev);
int perf_event_convert_init(struct prof_dev *dev);
void perf_event_convert_deinit(struct prof_dev *dev);
void perf_event_convert_read_tsc_conversion(struct prof_dev *dev, struct perf_mmap *map);
union perf_event *perf_event_convert(struct prof_dev *dev, union perf_event *event, bool writable);
int perf_timespec_init(struct prof_dev *dev);

struct perf_event_member {
    const char *name;
    int offset;
    int size;
    unsigned long deps;
    const char *doc;
    enum perf_event_sample_format format;
    void *private;
};

struct perf_event_member_cache {
    struct perf_evsel *evsel;
    struct perf_event_member *id;
    struct perf_event_member *read;
    struct perf_event_member *time;
    struct perf_event_member *cpu;
    struct perf_event_member *pid, *tid;
    struct perf_event_member *callchain;
    struct perf_event_member *raw;
    struct perf_event_member *branch_stack;
    struct perf_event_member *regs_user;
    struct perf_event_member *stack_user;
    struct perf_event_member *regs_intr;
    struct perf_event_member *aux;
    struct perf_event_member *members;
    int nr_members;
    u64 sample_type;
};

/*
 * perf-prof state of an evsel, its libperf private data: perf_evsel__delete()
 * frees it, see perf_evsel__set_priv().
 */
struct prof_evsel {
    struct tp *tp;   // evsel -> tp, set by tp_evsel_new()
    struct perf_event_member_cache *member_cache;  // sample layout, built on first use
    long cookie;     // profiler private mark, 0 if unset
};

int perf_evsel_link_tp(struct perf_evsel *evsel, struct tp *tp);
static inline struct tp *perf_evsel_tp(struct perf_evsel *evsel)
{
    struct prof_evsel *pe = perf_evsel__priv(evsel);
    return pe ? pe->tp : NULL;
}
int perf_evsel_set_cookie(struct perf_evsel *evsel, long cookie);
int perf_evsel_copy_priv(struct perf_evsel *dst, struct perf_evsel *src);
static inline long perf_evsel_cookie(struct perf_evsel *evsel)
{
    struct prof_evsel *pe = perf_evsel__priv(evsel);
    return pe ? pe->cookie : 0;
}
struct perf_event_member_cache *__perf_evsel_member_cache(struct perf_evsel *evsel);
static inline struct perf_event_member_cache *perf_evsel_member_cache(struct perf_evsel *evsel)
{
    struct prof_evsel *pe = perf_evsel__priv(evsel);
    if (likely(pe && pe->member_cache))
        return pe->member_cache;
    return __perf_evsel_member_cache(evsel);
}
struct perf_evsel *perf_event_evsel(struct prof_dev *dev, union perf_event *event);
struct perf_event_member_cache *perf_event_members(struct perf_evsel *evsel);
int perf_event_member_offset(struct perf_event_member_cache *cache,
                                 struct perf_event_member *member,
                                 union perf_event *event);
int perf_sample_read_size(struct perf_evsel *evsel, void *data);
int perf_event_callchain_offset(struct prof_dev *dev, union perf_event *event);
struct callchain_data;
void perf_event_build_callchain_data(struct perf_evsel *evsel,
                                     union perf_event *event,
                                     struct callchain_data *data);

//comm.c
int global_comm_ref(void);
void global_comm_unref(void);
char *global_comm_get(int pid);
void global_comm_flush(int pid);
#define NOTIFY_COMM_DELETE 1
struct comm_notify {
    struct list_head link;
    int (*notify)(struct comm_notify *notify, int pid, int state, u64 free_time);
};
void global_comm_register_notify(struct comm_notify *node);
void global_comm_unregister_notify(struct comm_notify *node);

#ifdef CONFIG_LIBBPF
/*
 * Scan every task's tid and comm with the iter/task BPF program
 * (bpf-skel/task_comm.bpf.c), calling @cb once per task.
 *
 * Returns 0 when the scan completed, -1 when BPF is unavailable or the
 * scan failed; the caller then falls back to reading /proc.
 */
int comm_bpf_scan(int (*cb)(int tid, const char *comm, void *arg), void *arg);
#endif


//sched.c
int sched_init(int nr_list, struct tp_list **tp_list);
void sched_event(int level, void *raw, int size, int cpu);
bool sched_wakeup_unnecessary(int level, void *raw, int size);


//trace.c
struct prof_dev *trace_dev_open(const char *event, struct perf_cpu_map *cpu_map, struct perf_thread_map *thread_map,
                 struct prof_dev *parent, void (*cb)(void *parent, void *raw), void (*hangup)(void *parent));


//list.c
typedef void (*list_events_cb)(char **evt_list, int evt_num, void *opaque);
void list_events(list_events_cb cb, void *opaque);

//perfeval.c
int perfeval_init(struct prof_dev *dev);
void perfeval_free(struct prof_dev *dev);
void perfeval_sample(struct prof_dev *dev, union perf_event *event, int cpu, int tid);
void perfeval_evaluate(struct prof_dev *dev);


//ptrace.c
int ptrace_attach(struct perf_thread_map *thread_map, struct prof_dev *dev);
void ptrace_detach(struct prof_dev *dev);
void ptrace_print(struct prof_dev *dev, int indent);
bool ptrace_detach_done(void);
void ptrace_exited(int pid);
int ptrace_stop(int pid, int status);
static inline bool ptraced_dev(struct prof_dev *dev) {
    return !list_empty(&dev->ptrace_list);
}

#define d_printf(__fmt, __args...) // printf(__fmt, ##__args)


//kcore.c
void kcore_ref(void);
void kcore_unref(void);
ssize_t kcore_read(unsigned long kaddr, void *buf, size_t count);

//kvm_exit_reason.c
const char *find_exit_reason(unsigned int isa, unsigned int val);

// pystack.c
int pystack_link(struct prof_dev *main_dev);
void pystack_unlink(struct prof_dev *main_dev);
union perf_event *
pystack_perf_event(struct prof_dev *main_dev, union perf_event *event, bool *writable, int reserved);


// misc.c
void ksymbol_dev_open(void *ksyms);
void ksymbol_dev_close(void);

#endif
