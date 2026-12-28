#ifndef MEM_COORDINATOR_H
#define MEM_COORDINATOR_H

#include <atomic>
#include <cstdint>
#include <linux/futex.h>
#include <memory>
#include <mutex>
#include <sys/syscall.h>
#include <time.h>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <vector>
#include "c.h"
#include "gs_thread.h"
#include "utils/memprot.h"

#define MEM_CHECK_INTERVAL 100L
const uint32 PriorityLevels = 2;

enum class SwapOutReason {
    MemoryPressure,
    Fairness,
};

inline const char *toString(SwapOutReason reason)
{
    switch (reason) {
        case SwapOutReason::MemoryPressure:
            return "MemoryPressure";
        case SwapOutReason::Fairness:
            return "Fairness";
        default:
            return "Unknown";
    }
}

inline uint64_t ShortId(uint64_t id)
{
    return id % 1000;
}

inline const char *cxtTypeName(VirCxtType t)
{
    switch (t) {
        case Vir_Join:
            return "join";
        case Vir_Agg:
            return "agg";
        case Vir_Sort:
            return "sort";
        case Vir_HashTable:
            return "hashtable";
        default:
            return "unknown";
    }
}

/*
 * Async-signal-safe pause state machine shared between MemCoordinator and
 * the worker thread's SIGUSR1/PROCSIG_PAUSE_FLAG handler (HandlePauseFlag).
 */
enum PauseState : uint32_t {
    PAUSE_IDLE = 0,
    PAUSE_REQUESTED = 1,
    PAUSE_ACCEPTED = 2,
    PAUSE_REJECTED = 3,
    PAUSE_RESUMING = 4,
};

static inline int QvmFutexWait(std::atomic<uint32_t> *addr, uint32_t expected,
                               const struct timespec *timeout = nullptr) noexcept
{
    return (int)syscall(SYS_futex, reinterpret_cast<uint32_t *>(addr), FUTEX_WAIT_PRIVATE, expected, timeout,
                        nullptr, 0);
}

static inline int QvmFutexWakeOne(std::atomic<uint32_t> *addr) noexcept
{
    return (int)syscall(SYS_futex, reinterpret_cast<uint32_t *>(addr), FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
}

struct QueryInfo {
    uint64 queryId;
    timeval queryStartTime; /* query start time */
    uint32 userPriority;    /* user-specified priority */
    Size totalSwapSize;
    ThreadId threadId;
    uint64 totalPauseTime;  /* query pause time (ms) */
    uint32 totalPauseCount; /* query pause count */
    std::vector<AllocSet> cxts;
    size_t curSwapCxtIdx; /* current context index being swapped out */
    std::vector<AllocSet> swappable_cxts;

    /* Async-signal-safe synchronization primitives (lock-free atomics + futex) */
    std::atomic<uint32_t> pauseState;
    std::atomic<uint32_t> workerWakeSeq;
    std::atomic<Size> pendingSwapSize;
    std::atomic<uint32_t> swapAckSeq;
    std::atomic<bool> unregistered;

    QueryInfo()
        : queryId(0),
          userPriority(0),
          totalSwapSize(0),
          threadId(0),
          totalPauseTime(0),
          totalPauseCount(0),
          curSwapCxtIdx(0),
          pauseState(PAUSE_IDLE),
          workerWakeSeq(0),
          pendingSwapSize(0),
          swapAckSeq(0),
          unregistered(false)
    {}

    bool isPaused() const noexcept
    {
        uint32_t st = pauseState.load(std::memory_order_acquire);
        return st == PAUSE_ACCEPTED || st == PAUSE_RESUMING;
    }
};

typedef QueryInfo *QuerySet;

struct Swaplet {
    std::shared_ptr<QueryInfo> query; /* owns QueryInfo while paused */
    uint64 timer_cnt;
    uint64 timerCntLimit;
    timeval pauseStartTime; /* time when the query was paused */
    Swaplet(std::shared_ptr<QueryInfo> query, uint64 timerCntLimit, timeval pauseStartTime)
        : query(std::move(query)), timer_cnt(0), timerCntLimit(timerCntLimit), pauseStartTime(pauseStartTime)
    {}
};

typedef std::vector<Swaplet>::iterator SwapletIter;

template <typename Func>
class Defer {
public:
    explicit Defer(Func &&f) noexcept : func(std::forward<Func>(f)), active(true)
    {}

    ~Defer() noexcept
    {
        if (active) {
            func();
        }
    }

    Defer(Defer &&other) noexcept : func(std::move(other.func)), active(other.active)
    {
        other.cancel();
    }

    Defer(const Defer &) = delete;
    Defer &operator=(const Defer &) = delete;
    Defer &operator=(Defer &&) = delete;

    void cancel() noexcept
    {
        active = false;
    }

private:
    Func func;
    bool active;
};

template <typename Func>
auto make_defer(Func &&f)
{
    return Defer<std::decay_t<Func>>(std::forward<Func>(f));
}

class MemCoordinator {
public:
    MemCoordinator();
    void registerCxt(AllocSet aset, uint32 userPriority, instr_time query_start_time);
    void perform_swap_out_chunk(std::shared_ptr<QueryInfo> query, AllocSet cxt);
    void perform_swap_in_query(QuerySet query);
    uint64 continue_swapping_current_query();
    void find_lowest_score_query(std::vector<std::shared_ptr<QueryInfo>> &queryQueue,
                                 std::shared_ptr<QueryInfo> &select_query);
    SwapletIter find_highest_score_query(std::vector<QuerySet> &skippedSets, SwapOutReason reason,
                                         uint64_t lastSwapOutSQLId);
    uint64 find_query_to_swap_out(SwapOutReason reason);
    bool find_query_to_swap_in(SwapOutReason reason, uint64_t lastSwapOutSQLId = 0);
    bool update_ctx_pause_timer(uint64_t loop_time_us);
    void unregisterCxt(AllocSet aset);
    int32 get_num_running_queries();
    bool has_swapped_queries() const noexcept { return !swappedSets.empty(); }
    int32 get_queryPriority(ThreadId threadId);

    std::atomic<bool> mem_state_changed; /* indicates memory state changed, e.g. query unregistered */

private:
    bool pause_query(std::shared_ptr<QueryInfo> &query, SwapOutReason reason);
    void resume_paused_query(QuerySet query);

    std::vector<std::shared_ptr<QueryInfo>> queryQueues[PriorityLevels];
    std::mutex queueLocks[PriorityLevels]; /* separate mutex for each priority level */
    std::vector<Swaplet> swappedSets;
    std::shared_ptr<QueryInfo> curSwapQuery; /* current query being swapped out */
    std::atomic<int32_t> registeredQueryCount;
    std::atomic<int32_t> swappedQueryCount;
};

extern void memCoordinator_registerCxt(AllocSet aset, uint32 userPriority, instr_time query_start_time);
extern void memCoordinator_unregisterCxt(AllocSet aset);
extern int32 memCoordinator_get_num_running_queries();
extern int32 memCoordinator_get_queryPriority(ThreadId threadId);
extern QueryInfo *memCoordinator_get_active_query_info() noexcept;

extern void MemCoordinatorMain();

#endif  // MEM_COORDINATOR_H
