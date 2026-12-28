#include "utils/mem_coordinator.h"
#include "c.h"
#include "knl/knl_thread.h"
#include "port.h"
#include "storage/backendid.h"
#include "storage/procsignal.h"
#include "utils/memprot.h"
#include <algorithm>
#include <cerrno>
#include <memory>
#include <mutex>

#define FLAG_CHECK_INTERVAL 50L
const int MaxWait = 20000;
#define WRITE_IO_SIZE (512 * 1024 * 1024L)  // 512MB
#define READ_IO_SIZE (WRITE_IO_SIZE)

static_assert(sizeof(std::atomic<uint32_t>) == sizeof(uint32_t), "QVM futex requires 32-bit atomic");
static_assert(alignof(std::atomic<uint32_t>) == alignof(uint32_t), "QVM futex requires 4-byte alignment");

/*
 * t_query_info owns the QueryInfo shared_ptr for the worker thread.
 * t_active_query_info publishes a lock-free raw pointer for the async signal
 * handler (HandlePauseFlag), which is cleared with a signal fence before
 * t_query_info is reset in unregisterCxt().
 */
thread_local std::shared_ptr<QueryInfo> t_query_info = nullptr;
thread_local std::atomic<QueryInfo *> t_active_query_info(nullptr);

static inline uint64 GetQvmSwapSliceSeconds()
{
    return (uint64)Max(1, g_instance.attr.attr_memory.qvm_swap_slice);
}

static inline Size GetQvmSwapChunkSizeBytes()
{
    Size bytes = ((Size)Max(4, g_instance.attr.attr_memory.qvm_swap_chunk_size)) << BITS_IN_KB;
    return TYPEALIGN(PAGESIZE, bytes);
}

static inline uint64 GetQvmSwapSliceUsecs()
{
    return GetQvmSwapSliceSeconds() * 1000000ULL;
}

/*
 * AllocSetIsValid
 *      True iff set is valid allocation set.
 */
#define AllocSetIsValid(set) PointerIsValid(set)

static Size AllocSwapOutChunk(AllocSet set)
{
    instr_time starttime, endtime;
    INSTR_TIME_SET_CURRENT(starttime);
    AssertArg(AllocSetIsValid(set));

    /* Calculate the remaining memory to be swapped */
    char *continuous_ptr = set->mmapPtr + set->mmapContinuousOffset + set->swapSize;
    Assert(set->swappableBytes == set->mmapOffset - set->mmapContinuousOffset);
    Size remaining = set->swappableBytes - set->swapSize;
    Size swap_chunk_size = GetQvmSwapChunkSizeBytes();
    Size swap_size = remaining < swap_chunk_size ? remaining : swap_chunk_size;

    if (lseek(set->mmapFd, set->swapSize, SEEK_SET) == -1) {
        perror("swap out file lseek");
        close(set->mmapFd);
        exit(EXIT_FAILURE);
    }

    for (Size total_written = 0; total_written < swap_size;) {
        Size chunk_remaining = swap_size - total_written;
        Size to_write = chunk_remaining < WRITE_IO_SIZE ? chunk_remaining : WRITE_IO_SIZE;
        ssize_t bytes_written = write(set->mmapFd, continuous_ptr + total_written, to_write);
        if (bytes_written < 0) {
            if (errno == EINTR) {
                continue;
            }
            ereport(ERROR, (errmsg("Swap out write failed on mmapFd %d: errno %d", set->mmapFd, errno)));
        }
        if ((Size)bytes_written != to_write) {
            ereport(ERROR, (errmsg("Partial swap out mmapFd %d, wrote %zd of %zu bytes", set->mmapFd, bytes_written,
                                   to_write)));
        }
        total_written += (Size)bytes_written;
    }
    if (fdatasync(set->mmapFd) == -1) {
        perror("fdatasync");
        close(set->mmapFd);
        exit(EXIT_FAILURE);
    }
    if (madvise(continuous_ptr, swap_size, MADV_DONTNEED) != 0) {
        perror("madvise swap out");
        munmap(set->mmapPtr, set->mmapSize);
        close(set->mmapFd);
        exit(EXIT_FAILURE);
    }

    /* Update swap progress */
    set->swapSize += swap_size;
    if (set->swapSize == set->swappableBytes) {
        set->hasSwapped = true;
    }
    INSTR_TIME_SET_CURRENT(endtime);
    auto totaltime = elapsed_time_ms(&starttime, &endtime);
    elog(LOG, "%zu: Swap out mmapFd[%s] %d, time: %zu ms, mmapPtr: %lx, ptr: %lx, size %zu, progress %zu",
         ShortId(set->queryId), cxtTypeName(set->cxtType), set->mmapFd, totaltime, (unsigned long)set->mmapPtr,
         (unsigned long)continuous_ptr, swap_size, set->swapSize);
    return swap_size;
}

static Size AllocSwapIn(AllocSet set)
{
    instr_time starttime, endtime;
    INSTR_TIME_SET_CURRENT(starttime);
    AssertArg(AllocSetIsValid(set));
    char *continuous_ptr = set->mmapPtr + set->mmapContinuousOffset;
    Size swap_size = set->swapSize;

    if (lseek(set->mmapFd, 0, SEEK_SET) == -1) {
        perror("swap in file lseek");
        close(set->mmapFd);
        exit(EXIT_FAILURE);
    }

    for (Size total_read = 0; total_read < swap_size;) {
        Size remaining = swap_size - total_read;
        Size to_read = remaining < READ_IO_SIZE ? remaining : READ_IO_SIZE;
        ssize_t bytes_read = read(set->mmapFd, continuous_ptr + total_read, to_read);
        if (bytes_read < 0) {
            if (errno == EINTR) {
                continue;
            }
            ereport(ERROR, (errmsg("Swap in read failed on mmapFd %d: errno %d", set->mmapFd, errno)));
        }
        if ((Size)bytes_read != to_read) {
            ereport(ERROR,
                    (errmsg("Partial swap in mmapFd %d, read %zd of %zu bytes", set->mmapFd, bytes_read, to_read)));
        }
        total_read += (Size)bytes_read;
    }

    set->swapSize = 0;
    set->hasSwapped = false;
    INSTR_TIME_SET_CURRENT(endtime);
    auto totaltime = elapsed_time_ms(&starttime, &endtime);
    elog(LOG, "%zu: Swap in mmapFd[%s] %d, time: %zu ms, mmapPtr: %lx, ptr: %lx, size %zu", ShortId(set->queryId),
         cxtTypeName(set->cxtType), set->mmapFd, totaltime, (unsigned long)set->mmapPtr,
         (unsigned long)continuous_ptr, swap_size);
    return swap_size;
}

void MemCoordinator::perform_swap_out_chunk(std::shared_ptr<QueryInfo> query, AllocSet cxt)
{
    elog(LOG, "before Swap out dynamic_used_memory: %d", gs_dynamic_used_memory_info());
    instr_time swapStartTime, swapEndTime;
    INSTR_TIME_SET_CURRENT(swapStartTime);
    auto swap_size = AllocSwapOutChunk(cxt);

    /* Ask the paused worker thread to release its thread-local memory accounting */
    uint32_t prevAck = query->swapAckSeq.load(std::memory_order_acquire);
    query->pendingSwapSize.store(swap_size, std::memory_order_release);
    query->workerWakeSeq.fetch_add(1, std::memory_order_seq_cst);
    QvmFutexWakeOne(&query->workerWakeSeq);
    while (query->swapAckSeq.load(std::memory_order_acquire) == prevAck) {
        QvmFutexWait(&query->swapAckSeq, prevAck, nullptr);
    }

    if (cxt->hasSwapped) {
        query->curSwapCxtIdx++;
    }
    query->totalSwapSize += swap_size;
    INSTR_TIME_SET_CURRENT(swapEndTime);
    auto swap_out_time = elapsed_time_ms(&swapStartTime, &swapEndTime);
    elog(LOG, "after Swap out dynamic_used_memory: %d, totalSwapSize %zu MB, time %zu ms",
         gs_dynamic_used_memory_info(), query->totalSwapSize >> BITS_IN_MB, swap_out_time);
}

void MemCoordinator::perform_swap_in_query(QuerySet query)
{
    Size total_swap_size = query->totalSwapSize;
    instr_time swapStartTime, swapEndTime;
    INSTR_TIME_SET_CURRENT(swapStartTime);
    for (auto &cxt : query->cxts) {
        if (cxt->swapSize > 0) {
            total_swap_size -= AllocSwapIn(cxt);
        }
    }
    INSTR_TIME_SET_CURRENT(swapEndTime);
    auto swap_in_time = elapsed_time_ms(&swapStartTime, &swapEndTime);
    Assert(!total_swap_size);
    elog(LOG, "before Swap in dynamic_used_memory: %d, totalSwapSize %zu MB, time %zu ms",
         gs_dynamic_used_memory_info(), query->totalSwapSize >> BITS_IN_MB, swap_in_time);
    query->totalSwapSize = 0;
}

uint64 MemCoordinator::continue_swapping_current_query()
{
    if (!curSwapQuery) {
        return 0;
    }

    auto query = curSwapQuery;
    size_t idx = query->curSwapCxtIdx;

    if (idx < query->swappable_cxts.size()) {
        Assert(query->isPaused());
        AllocSet cxt = query->swappable_cxts[idx];
        perform_swap_out_chunk(query, cxt);
        return query->queryId;
    } else {
        /* All contexts of this query are swapped, clear curSwapQuery for next selection */
        curSwapQuery = nullptr;
        return 0;
    }
}

MemCoordinator memCoordinator;

MemCoordinator::MemCoordinator()
    : mem_state_changed(false), registeredQueryCount(0), swappedQueryCount(0)
{}

void MemCoordinator::registerCxt(AllocSet aset, uint32 userPriority, instr_time query_start_time)
{
    uint32 priority = (userPriority < PriorityLevels) ? userPriority : (PriorityLevels - 1);
    t_thrd.storage_cxt.critical_section_depth++;
    std::atomic_signal_fence(std::memory_order_seq_cst);
    auto defer = make_defer([&]() noexcept {
        std::atomic_signal_fence(std::memory_order_seq_cst);
        t_thrd.storage_cxt.critical_section_depth--;
        Assert(t_thrd.storage_cxt.critical_section_depth >= 0);
    });

    /* Lock the specific queue for this priority */
    std::lock_guard<std::mutex> lock(queueLocks[priority]);

    std::vector<std::shared_ptr<QueryInfo>> &queryQueue = queryQueues[priority];

    /* Find the QueryInfo with the matching queryId */
    auto it = queryQueue.end();
    for (auto iter = queryQueue.begin(); iter != queryQueue.end(); ++iter) {
        if ((*iter)->queryId == aset->queryId) {
            it = iter;
            break;
        }
    }

    if (it != queryQueue.end()) {
        (*it)->cxts.emplace_back(aset);
    } else {
        auto newQueryInfo = std::make_shared<QueryInfo>();
        newQueryInfo->queryId = aset->queryId;
        newQueryInfo->queryStartTime = query_start_time;
        newQueryInfo->threadId = aset->threadId;
        newQueryInfo->userPriority = priority;
        newQueryInfo->cxts.emplace_back(aset);
        t_query_info = newQueryInfo;
        t_active_query_info.store(newQueryInfo.get(), std::memory_order_release);

        queryQueue.push_back(std::move(newQueryInfo));
        registeredQueryCount.fetch_add(1, std::memory_order_release);
        elog(LOG, "register query %zu, userPriority %u, max_dynamic_memory: %u, dynamic_used_memory: %u",
             ShortId(aset->queryId), priority, gs_max_dynamic_memory_info(), gs_dynamic_used_memory_info());
    }

    elog(DEBUG1,
         "%zu: registerCxt mmapFd[%s] %d, mmapPtr %lx, dynamic_used_memory: %u, mmapSize %zu bytes, maxSpaceSize %zu "
         "bytes",
         ShortId(aset->queryId), cxtTypeName(aset->cxtType), aset->mmapFd, (unsigned long)aset->mmapPtr,
         gs_dynamic_used_memory_info(), aset->mmapSize, aset->maxSpaceSize);
}

void MemCoordinator::find_lowest_score_query(std::vector<std::shared_ptr<QueryInfo>> &queryQueue,
                                             std::shared_ptr<QueryInfo> &select_query)
{
    uint64 lowest_score = UINT64_MAX;
    std::shared_ptr<QueryInfo> lowest_score_query = nullptr;
    Size max_rough_swappable_size = 0;
    Size min_swappable_size = (Size)u_sess->attr.attr_sql.swap_cxt_min_size << BITS_IN_KB;

    for (auto &query : queryQueue) {
        if (query->isPaused() || query->unregistered.load(std::memory_order_acquire)) {
            continue;
        }

        auto score = query->totalPauseTime;

        Size rough_swappable_size = 0;
        for (auto &cxt : query->cxts) {
            Assert(!cxt->hasSwapped);
            if (cxt->swappableBytes > min_swappable_size) {
                rough_swappable_size += cxt->swappableBytes;
            }
        }
        elog(DEBUG1, "Finding lowest score: %zu, score %zu, size %zu, totalPauseCount %u, totalPauseTime %zu ms",
             ShortId(query->queryId), score, rough_swappable_size, query->totalPauseCount, query->totalPauseTime);

        if (rough_swappable_size == 0) {
            continue;
        }

        if (score < lowest_score) {
            lowest_score = score;
            lowest_score_query = query;
            max_rough_swappable_size = rough_swappable_size;
        } else if (score == lowest_score && rough_swappable_size > max_rough_swappable_size) {
            lowest_score_query = query;
            max_rough_swappable_size = rough_swappable_size;
        }
    }

    if (lowest_score_query == nullptr) {
        select_query = nullptr;
        elog(DEBUG1, "Cannot find query to swap out, queryQueue.size %zu, swappedSets.size %zu", queryQueue.size(),
             swappedSets.size());
        return;
    }

    select_query = lowest_score_query;
    lowest_score_query->swappable_cxts.clear();
    for (auto &cxt : lowest_score_query->cxts) {
        if (cxt->swappableBytes > min_swappable_size) {
            lowest_score_query->swappable_cxts.push_back(cxt);
        }
    }
    elog(LOG, "Select query %zu to swap out, rough size %zu MB, swappable cxts: %zu", ShortId(select_query->queryId),
         max_rough_swappable_size >> BITS_IN_MB, select_query->swappable_cxts.size());
}

SwapletIter MemCoordinator::find_highest_score_query(std::vector<QuerySet> &skippedSets, SwapOutReason reason,
                                                     uint64_t lastSwapOutSQLId)
{
    SwapletIter highest_score_it = swappedSets.end();
    uint64 highest_score = 0;

    for (auto it = swappedSets.begin(); it != swappedSets.end(); ++it) {
        QuerySet query = it->query.get();
        auto score = query->totalPauseTime + it->timer_cnt / 1000;

        elog(DEBUG1, "Swaplet %zu, score %zu, size %zu, totalPauseCount %u, totalPauseTime %zu, timer_cnt %zu",
             ShortId(query->queryId), score, query->totalSwapSize, query->totalPauseCount, query->totalPauseTime,
             it->timer_cnt);

        if (std::find(skippedSets.begin(), skippedSets.end(), query) != skippedSets.end()) {
            continue;
        }

        if (reason == SwapOutReason::Fairness && lastSwapOutSQLId == query->queryId) {
            skippedSets.push_back(query);
            continue;
        }

        if (score >= highest_score) {
            highest_score = score;
            highest_score_it = it;
        }
    }

    if (highest_score_it == swappedSets.end()) {
        elog(DEBUG1, "Cannot find query to swap in swappedSets");
        return swappedSets.end();
    }

    auto query = highest_score_it->query;
    Assert(query->isPaused());
    elog(DEBUG1, "Select query %zu to swap in", ShortId(query->queryId));
    return highest_score_it;
}

bool MemCoordinator::pause_query(std::shared_ptr<QueryInfo> &query, SwapOutReason reason)
{
    const uint64_t totalTimeoutUs = (uint64_t)FLAG_CHECK_INTERVAL * (uint64_t)MaxWait;
    const int maxRejectRetries = 2000;

    for (int attempt = 0; attempt < maxRejectRetries; attempt++) {
        if (query->unregistered.load(std::memory_order_acquire)) {
            return false;
        }
        if (reason == SwapOutReason::MemoryPressure && !gs_sysmemory_busy_new()) {
            return false;
        }

        query->pendingSwapSize.store(0, std::memory_order_relaxed);
        query->pauseState.store(PAUSE_REQUESTED, std::memory_order_release);
        SendProcSignal(query->threadId, PROCSIG_PAUSE_FLAG, InvalidBackendId);

        instr_time waitStart, waitNow;
        INSTR_TIME_SET_CURRENT(waitStart);
        uint32_t st = query->pauseState.load(std::memory_order_acquire);
        while (st == PAUSE_REQUESTED) {
            if (query->unregistered.load(std::memory_order_acquire)) {
                if (query->pauseState.compare_exchange_strong(st, PAUSE_IDLE, std::memory_order_acq_rel)) {
                    return false;
                }
                continue;
            }
            INSTR_TIME_SET_CURRENT(waitNow);
            if (elapsed_time_us(&waitStart, &waitNow) >= totalTimeoutUs) {
                if (query->pauseState.compare_exchange_strong(st, PAUSE_IDLE, std::memory_order_acq_rel)) {
                    elog(LOG, "Wait for query %zu to pause timed out; skipping.", ShortId(query->queryId));
                    return false;
                }
                continue;
            }
            struct timespec ts = {0, 5000000L}; /* 5ms step so unregistered is checked promptly */
            QvmFutexWait(&query->pauseState, PAUSE_REQUESTED, &ts);
            st = query->pauseState.load(std::memory_order_acquire);
        }

        if (st == PAUSE_ACCEPTED) {
            elog(LOG, "Pause accepted by query %zu", ShortId(query->queryId));
            return true;
        }

        if (st == PAUSE_REJECTED) {
            query->pauseState.store(PAUSE_IDLE, std::memory_order_release);
            elog(DEBUG1, "Pause rejected by query %zu. Retrying.", ShortId(query->queryId));
            pg_usleep(FLAG_CHECK_INTERVAL);
            continue;
        }

        return false;
    }

    elog(LOG, "Pause rejected too many times by query %zu; skipping.", ShortId(query->queryId));
    return false;
}

void MemCoordinator::resume_paused_query(QuerySet query)
{
    query->pauseState.store(PAUSE_RESUMING, std::memory_order_release);
    query->workerWakeSeq.fetch_add(1, std::memory_order_seq_cst);
    QvmFutexWakeOne(&query->workerWakeSeq);

    instr_time waitStart, waitNow;
    INSTR_TIME_SET_CURRENT(waitStart);
    const uint64_t resumeTimeoutUs = (uint64_t)FLAG_CHECK_INTERVAL * (uint64_t)MaxWait * 10ULL;
    while (query->pauseState.load(std::memory_order_acquire) == PAUSE_RESUMING) {
        struct timespec ts = {0, 10000000L}; /* 10ms */
        QvmFutexWait(&query->pauseState, PAUSE_RESUMING, &ts);
        INSTR_TIME_SET_CURRENT(waitNow);
        if (elapsed_time_us(&waitStart, &waitNow) >= resumeTimeoutUs) {
            ereport(ERROR, (errmsg("Wait query %zu resume timeout", ShortId(query->queryId))));
        }
    }
}

uint64 MemCoordinator::find_query_to_swap_out(SwapOutReason reason)
{
    /* Only swap out when there are more than 1 running queries */
    if (get_num_running_queries() <= 1) {
        return 0;
    }

    if (reason == SwapOutReason::Fairness && swappedSets.empty()) {
        return 0;
    }

    auto boundPriority = PriorityLevels - 2;
    for (int checkPriority = 0; checkPriority <= (int)boundPriority; checkPriority++) {
        std::shared_ptr<QueryInfo> query = nullptr;
        {
            std::lock_guard<std::mutex> lock(queueLocks[checkPriority]);
            if (queryQueues[checkPriority].empty()) {
                continue;
            }
            find_lowest_score_query(queryQueues[checkPriority], query);
        }

        if (!query || query->swappable_cxts.empty()) {
            continue;
        }

        if (reason == SwapOutReason::MemoryPressure && !gs_sysmemory_busy_new()) {
            return 0;
        }

        if (!pause_query(query, reason)) {
            continue;
        }

        /*
         * Now that the worker is safely paused, refresh swappable_cxts from
         * query->cxts in case a context was unregistered right before pause.
         */
        Size min_swappable_size = (Size)u_sess->attr.attr_sql.swap_cxt_min_size << BITS_IN_KB;
        query->swappable_cxts.clear();
        for (auto &cxt : query->cxts) {
            if (cxt->swappableBytes > min_swappable_size) {
                query->swappable_cxts.push_back(cxt);
            }
        }
        if (query->swappable_cxts.empty()) {
            resume_paused_query(query.get());
            continue;
        }

        instr_time pauseStartTime;
        INSTR_TIME_SET_CURRENT(pauseStartTime);
        auto runtime = elapsed_time_ms(&query->queryStartTime, &pauseStartTime);
        elog(LOG, "pause %zu: totalPauseCount %u, totalPauseTime %zu ms, runtime %zu ms, priority %u, reason %s",
             ShortId(query->queryId), query->totalPauseCount, query->totalPauseTime, runtime, query->userPriority,
             toString(reason));
        query->totalPauseCount++;
        swappedSets.push_back(Swaplet(query, GetQvmSwapSliceUsecs(), pauseStartTime));
        swappedQueryCount.fetch_add(1, std::memory_order_release);
        if (reason == SwapOutReason::MemoryPressure) {
            elog(LOG, "SwappedAset size: %zu", swappedSets.size());
        }

        /* Perform the first chunk swap-out */
        curSwapQuery = query;
        query->curSwapCxtIdx = 0;
        perform_swap_out_chunk(query, query->swappable_cxts[0]);
        return query->queryId;
    }

    return 0;
}

bool MemCoordinator::find_query_to_swap_in(SwapOutReason reason, uint64_t lastSwapOutSQLId)
{
    std::vector<QuerySet> skippedSets;
    const int MAX_RETRIES = 100;

    if (swappedSets.empty()) {
        return false;
    }

    while (!swappedSets.empty()) {
        if (skippedSets.size() == swappedSets.size()) {
            return false;
        }
        if (skippedSets.size() > swappedSets.size() || skippedSets.size() >= (size_t)MAX_RETRIES) {
            ereport(ERROR, (errmsg("skippedSets error, swappedSets.size: %zu, skippedSets.size %zu",
                                   swappedSets.size(), skippedSets.size())));
        }

        auto swaplet_iter = find_highest_score_query(skippedSets, reason, lastSwapOutSQLId);
        if (swaplet_iter == swappedSets.end()) {
            continue;
        }

        std::shared_ptr<QueryInfo> query = swaplet_iter->query;
        /* If no other queries are running, force swap-in */
        bool force_swap_in = (get_num_running_queries() == 0);
        if (gs_sysmemory_will_busy(query->totalSwapSize) && query->userPriority < PriorityLevels - 1 &&
            !force_swap_in) {
            skippedSets.push_back(query.get());
            elog(DEBUG1, "sysmemory will busy");
            continue;
        }
        if (!gs_sysmemory_avail(query->totalSwapSize)) {
            skippedSets.push_back(query.get());
            elog(DEBUG1, "sysmemory not available");
            continue;
        }

        /* Swap in all contexts while worker is paused, finalize metadata, then resume */
        perform_swap_in_query(query.get());

        instr_time pauseEndTime;
        INSTR_TIME_SET_CURRENT(pauseEndTime);
        auto pausetime = elapsed_time_ms(&swaplet_iter->pauseStartTime, &pauseEndTime);
        auto runtime = elapsed_time_ms(&query->queryStartTime, &pauseEndTime);
        uint64 timer_cnt_ms = swaplet_iter->timer_cnt / 1000;
        query->totalPauseTime += pausetime;

        swappedSets.erase(swaplet_iter);
        swappedQueryCount.fetch_sub(1, std::memory_order_release);
        if (query.get() == curSwapQuery.get()) {
            curSwapQuery = nullptr;
        }

        resume_paused_query(query.get());
        elog(LOG, "after Swap in dynamic_used_memory: %u", gs_dynamic_used_memory_info());
        elog(LOG,
             "resume %zu: timer_cnt %zu ms, pause %zu ms, totalPauseCount %u, totalPauseTime %zu ms, runtime %zu ms, "
             "reason %s",
             ShortId(query->queryId), timer_cnt_ms, pausetime, query->totalPauseCount,
             query->totalPauseTime, runtime, toString(reason));
        if (reason == SwapOutReason::MemoryPressure) {
            elog(LOG, "SwappedAset size: %zu", swappedSets.size());
        }
        return true;
    }
    return false;
}

bool MemCoordinator::update_ctx_pause_timer(uint64_t loop_time_us)
{
    bool needUpdate = false;

    for (auto &swappedSet : swappedSets) {
        swappedSet.timer_cnt += loop_time_us;
        if (swappedSet.timer_cnt >= swappedSet.timerCntLimit) {
            needUpdate = true;
            auto query = swappedSet.query;
            if (get_num_running_queries() > 1) {
                elog(LOG, "update query %zu, timer_cnt %zu us, totalPauseCount %u, totalPauseTime %zu ms",
                     ShortId(query->queryId), swappedSet.timer_cnt, query->totalPauseCount, query->totalPauseTime);
            }
        }
    }
    return needUpdate;
}

void MemCoordinator::unregisterCxt(AllocSet aset)
{
    if (!t_query_info) {
        return;
    }
    auto priority = t_query_info->userPriority;
    bool foundCxt = false;
    bool foundQuery = false;
    bool removedLastCxt = false;

    {
        t_thrd.storage_cxt.critical_section_depth++;
        std::atomic_signal_fence(std::memory_order_seq_cst);
        auto defer = make_defer([&]() noexcept {
            std::atomic_signal_fence(std::memory_order_seq_cst);
            t_thrd.storage_cxt.critical_section_depth--;
            Assert(t_thrd.storage_cxt.critical_section_depth >= 0);
        });

        {
            std::lock_guard<std::mutex> lock(queueLocks[priority]);
            std::vector<std::shared_ptr<QueryInfo>> &queryQueue = queryQueues[priority];

            for (auto queryIt = queryQueue.begin(); queryIt != queryQueue.end(); ++queryIt) {
                if ((*queryIt)->queryId == aset->queryId) {
                    foundQuery = true;
                    auto &cxts = (*queryIt)->cxts;
                    for (auto cxtIt = cxts.begin(); cxtIt != cxts.end(); ++cxtIt) {
                        if (*cxtIt == aset) {
                            foundCxt = true;
                            cxts.erase(cxtIt);

                            instr_time endtime;
                            INSTR_TIME_SET_CURRENT(endtime);
                            auto runtime = elapsed_time_ms(&((*queryIt)->queryStartTime), &endtime);
                            elog(DEBUG1,
                                 "%zu: unregisterCxt mmapFd[%s] %d, runtime %zu ms, mmapOffset %zu, totalSpace %zu, "
                                 "dynamic_used_memory: %u",
                                 ShortId(aset->queryId), cxtTypeName(aset->cxtType), aset->mmapFd, runtime,
                                 aset->mmapOffset, aset->totalSpace, gs_dynamic_used_memory_info());

                            if (cxts.empty()) {
                                (*queryIt)->unregistered.store(true, std::memory_order_release);
                                QvmFutexWakeOne(&(*queryIt)->pauseState);
                                elog(LOG,
                                     "unregister query %zu, runtime %zu ms, totalPauseTime %zu ms, "
                                     "totalPauseCount %u, priority %u",
                                     ShortId((*queryIt)->queryId), runtime, (*queryIt)->totalPauseTime,
                                     (*queryIt)->totalPauseCount, (*queryIt)->userPriority);
                                queryQueue.erase(queryIt);
                                registeredQueryCount.fetch_sub(1, std::memory_order_release);
                                removedLastCxt = true;
                            }

                            mem_state_changed.store(true, std::memory_order_release);
                            break;
                        }
                    }
                    break;
                }
            }
        }

        if (removedLastCxt) {
            /*
             * Unpublish raw signal-handler pointer before releasing t_query_info
             * so HandlePauseFlag() can never observe a destroyed QueryInfo.
             */
            t_active_query_info.store(nullptr, std::memory_order_release);
            std::atomic_signal_fence(std::memory_order_seq_cst);
            t_query_info.reset();
        }
    }

    if (!foundQuery) {
        ereport(ERROR, (errmsg("QueryInfo not found, queryId: %zu", ShortId(aset->queryId))));
    }
    if (!foundCxt) {
        ereport(ERROR, (errmsg("Cxt not found, queryId: %zu, mmapFd %d", ShortId(aset->queryId), aset->mmapFd)));
    }
}

int32 MemCoordinator::get_num_running_queries()
{
    int32 registered = registeredQueryCount.load(std::memory_order_acquire);
    int32 swapped = swappedQueryCount.load(std::memory_order_acquire);
    return registered > swapped ? (registered - swapped) : 0;
}

/* Background thread managing virtual memory contexts and query-level swapping */
void MemCoordinatorMain()
{
    elog(LOG, "MemCoordinatorMain started, qvm_swap_slice %lu s, qvm_swap_chunk_size %lu KB",
         (unsigned long)GetQvmSwapSliceSeconds(), (unsigned long)(GetQvmSwapChunkSizeBytes() >> BITS_IN_KB));
    instr_time starttime, endtime;
    uint64_t loop_time_us = 0;
    uint64_t idle_retry_ticks = 0;
    memCoordinator.mem_state_changed.store(false, std::memory_order_release);

    for (;;) {
        INSTR_TIME_SET_CURRENT(starttime);
        auto needUpdate = memCoordinator.update_ctx_pause_timer(loop_time_us);

        /* Timeslice expired: rotate another low-priority query out and swap in */
        if (needUpdate) {
            bool swapInSuccess = false;
            uint64_t foundSQLId = 0;
            while (!swapInSuccess) {
                while (memCoordinator.continue_swapping_current_query()) {
                    swapInSuccess = memCoordinator.find_query_to_swap_in(SwapOutReason::Fairness, foundSQLId);
                    if (swapInSuccess) {
                        break;
                    }
                }
                if (!swapInSuccess) {
                    foundSQLId = memCoordinator.find_query_to_swap_out(SwapOutReason::Fairness);
                    if (foundSQLId) {
                        swapInSuccess = memCoordinator.find_query_to_swap_in(SwapOutReason::Fairness, foundSQLId);
                    } else {
                        break;
                    }
                }
            }
        }

        bool sysBusy = gs_sysmemory_busy_new();
        if (sysBusy) {
            idle_retry_ticks = 0;
            if (!memCoordinator.continue_swapping_current_query()) {
                memCoordinator.find_query_to_swap_out(SwapOutReason::MemoryPressure);
            }
        } else if (memCoordinator.has_swapped_queries()) {
            bool shouldTrySwapIn = memCoordinator.mem_state_changed.exchange(false, std::memory_order_acq_rel);
            if (!shouldTrySwapIn &&
                (memCoordinator.get_num_running_queries() == 0 || ++idle_retry_ticks >= 100)) {
                shouldTrySwapIn = true;
            }
            if (shouldTrySwapIn) {
                idle_retry_ticks = 0;
                int swap_in_cnt = 0;
                while (!gs_sysmemory_busy_new() &&
                       memCoordinator.find_query_to_swap_in(SwapOutReason::MemoryPressure)) {
                    swap_in_cnt++;
                }
                if (swap_in_cnt > 0) {
                    elog(LOG, "System memory available: swap in %d", swap_in_cnt);
                }
            }
        } else {
            memCoordinator.mem_state_changed.store(false, std::memory_order_release);
            idle_retry_ticks = 0;
        }

        pg_usleep(MEM_CHECK_INTERVAL);
        INSTR_TIME_SET_CURRENT(endtime);
        loop_time_us = elapsed_time_us(&starttime, &endtime);
    }
    elog(LOG, "MemCoordinatorMain ended");
}

int32 MemCoordinator::get_queryPriority(ThreadId threadId)
{
    if (!t_query_info) {
        return 0;
    }
    return t_query_info->userPriority;
}

void memCoordinator_registerCxt(AllocSet aset, uint32 userPriority, instr_time query_start_time)
{
    memCoordinator.registerCxt(aset, userPriority, query_start_time);
}

void memCoordinator_unregisterCxt(AllocSet aset)
{
    memCoordinator.unregisterCxt(aset);
}

FORCE_INLINE int32 memCoordinator_get_num_running_queries()
{
    return memCoordinator.get_num_running_queries();
}

FORCE_INLINE int32 memCoordinator_get_queryPriority(ThreadId threadId)
{
    return memCoordinator.get_queryPriority(threadId);
}

FORCE_INLINE QueryInfo *memCoordinator_get_active_query_info() noexcept
{
    return t_active_query_info.load(std::memory_order_acquire);
}
