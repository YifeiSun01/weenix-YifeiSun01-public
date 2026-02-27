#include "api/syscall.h"
#include "errno.h"
#include "fs/vfs.h"
#include "globals.h"
#include "main/apic.h"
#include "main/inits.h"
#include "types.h"
#include "util/debug.h"
#include <util/time.h>

/*==========
 * Variables
 *=========*/

static ktqueue_t kt_runq CORE_SPECIFIC_DATA;
static context_t *last_thread_context CORE_SPECIFIC_DATA;

/*===================
 * Preemption helpers
 *==================*/

inline void preemption_disable()
{
    if (curthr)
        curthr->kt_preemption_count++;
}

inline void preemption_enable()
{
    if (curthr)
    {
        KASSERT(curthr->kt_preemption_count);
        curthr->kt_preemption_count--;
    }
}

inline void preemption_reset()
{
    KASSERT(curthr);
    curthr->kt_preemption_count = 0;
}

inline long preemption_enabled()
{
    return curthr && !curthr->kt_preemption_count;
}

/*==================
 * ktqueue functions
 *=================*/

void sched_queue_init(ktqueue_t *queue)
{
    list_init(&queue->tq_list);
    queue->tq_size = 0;
}

static void ktqueue_enqueue(ktqueue_t *queue, kthread_t *thr)
{
    KASSERT(queue);
    KASSERT(thr);
    KASSERT(!thr->kt_wchan);

    list_assert_sanity(&queue->tq_list);
    list_insert_head(&queue->tq_list, &thr->kt_qlink);
    list_assert_sanity(&queue->tq_list);

    thr->kt_wchan = queue;
    queue->tq_size++;
}

static kthread_t *ktqueue_dequeue(ktqueue_t *queue)
{
    if (sched_queue_empty(queue))
        return NULL;

    list_assert_sanity(&queue->tq_list);

    list_link_t *link = queue->tq_list.l_prev;
    kthread_t *thr = list_item(link, kthread_t, kt_qlink);
    list_remove(link);
    thr->kt_wchan = NULL;

    list_assert_sanity(&queue->tq_list);

    queue->tq_size--;
    return thr;
}

static void ktqueue_remove(ktqueue_t *queue, kthread_t *thr)
{
    KASSERT(queue);
    KASSERT(thr);
    KASSERT(thr->kt_qlink.l_next && thr->kt_qlink.l_prev);

    list_remove(&thr->kt_qlink);
    thr->kt_wchan = NULL;
    queue->tq_size--;
    list_assert_sanity(&queue->tq_list);
}

inline long sched_queue_empty(ktqueue_t *queue) { return queue->tq_size == 0; }

/*==========
 * Functions
 *=========*/

void sched_init(void)
{
    sched_queue_init(GET_CSD(curcore.kc_id, ktqueue_t, kt_runq));
}

/*
 * Cancellable sleep: mark state, switch away; on return, if cancelled => -EINTR.
 */
long sched_cancellable_sleep_on(ktqueue_t *queue)
{
    KASSERT(queue);
    KASSERT(curthr);

    curthr->kt_state = KT_SLEEP_CANCELLABLE;
    sched_switch(queue);

    if (curthr->kt_cancelled)
        return -EINTR;
    return 0;
}

/*
 * Cancel a thread. If it's cancellably sleeping, remove it from its sleep queue
 * and put it on runqueue. Always mark cancelled regardless of state.
 */
void sched_cancel(kthread_t *thr)
{
    KASSERT(thr);

    uint8_t oldipl = intr_setipl(IPL_HIGH);

    thr->kt_cancelled = 1;

    if (thr->kt_state == KT_SLEEP_CANCELLABLE && thr->kt_wchan)
    {
        ktqueue_remove(thr->kt_wchan, thr);
        thr->kt_state = KT_RUNNABLE;

        ktqueue_t *runq = GET_CSD(curcore.kc_id, ktqueue_t, kt_runq);
        ktqueue_enqueue(runq, thr);
    }

    intr_setipl(oldipl);
}

/*
 * Switch into core scheduler loop (core_switch()).
 * curthr must NOT be KT_ON_CPU on entry.
 */
void sched_switch(ktqueue_t *queue)
{
    KASSERT(!curthr || curthr->kt_state != KT_ON_CPU);

    /* Save whether interrupts were enabled */
    int were_enabled = intr_enabled();
    uint8_t oldipl = intr_getipl();

    intr_disable();
    intr_setipl(IPL_LOW);

    curcore.kc_queue = queue;

    last_thread_context = curthr ? &curthr->kt_ctx : NULL;

    /* Switch to the core context; core_switch will pick next thread */
    KASSERT(curthr);
    context_switch(&curthr->kt_ctx, &curcore.kc_ctx);

    /* Restore IPL and interrupt enable state */
    intr_setipl(oldipl);
    if (were_enabled)
        intr_enable();
}

/*
 * Set the state of the current thread to runnable and sched_switch() with the
 * current core's runq.
 */
void sched_yield()
{
    KASSERT(curthr->kt_state == KT_ON_CPU);
    curthr->kt_state = KT_RUNNABLE;

    ktqueue_t *runq = GET_CSD(curcore.kc_id, ktqueue_t, kt_runq);
    sched_switch(runq);
}

/*
 * Make a non-current thread runnable by enqueuing it on the run queue.
 */
void sched_make_runnable(kthread_t *thr)
{
    KASSERT(thr);
    KASSERT(thr != curthr);

    uint8_t oldipl = intr_setipl(IPL_HIGH);

    thr->kt_state = KT_RUNNABLE;

    ktqueue_t *runq = GET_CSD(curcore.kc_id, ktqueue_t, kt_runq);
    ktqueue_enqueue(runq, thr);

    intr_setipl(oldipl);
}

/*
 * Uncancellable sleep.
 */
void sched_sleep_on(ktqueue_t *q)
{
    KASSERT(q);
    KASSERT(curthr);

    curthr->kt_state = KT_SLEEP;
    sched_switch(q);
}

/*
 * Wake one thread from q (if any) and make it runnable.
 */
void sched_wakeup_on(ktqueue_t *q, kthread_t **ktp)
{
    KASSERT(q);

    uint8_t oldipl = intr_setipl(IPL_HIGH);

    kthread_t *thr = ktqueue_dequeue(q);
    if (ktp)
        *ktp = thr;

    if (thr)
    {
        thr->kt_state = KT_RUNNABLE;

        ktqueue_t *runq = GET_CSD(curcore.kc_id, ktqueue_t, kt_runq);
        ktqueue_enqueue(runq, thr);
    }

    intr_setipl(oldipl);
}

/*
 * Wake all threads from q and make them runnable.
 */
void sched_broadcast_on(ktqueue_t *q)
{
    KASSERT(q);

    uint8_t oldipl = intr_setipl(IPL_HIGH);

    while (!sched_queue_empty(q))
    {
        kthread_t *thr = ktqueue_dequeue(q);
        KASSERT(thr);

        thr->kt_state = KT_RUNNABLE;

        ktqueue_t *runq = GET_CSD(curcore.kc_id, ktqueue_t, kt_runq);
        ktqueue_enqueue(runq, thr);
    }

    intr_setipl(oldipl);
}

/*
 * core_switch(): fix one critical bug: clear kc_queue after using it.
 * (Otherwise next iteration will try to enqueue NULL).
 */
void core_switch()
{
    while (1)
    {
        KASSERT(!intr_enabled());
        KASSERT(!curthr || curthr->kt_state != KT_ON_CPU);

        if (curcore.kc_queue)
        {
            KASSERT(curthr);
            ktqueue_enqueue(curcore.kc_queue, curthr);
            curcore.kc_queue = NULL; /* IMPORTANT */
        }

        curproc = &idleproc;
        curthr = NULL;

        ktqueue_t *runq = GET_CSD(curcore.kc_id, ktqueue_t, kt_runq);

        kthread_t *next_thread = NULL;
        while (1)
        {
            next_thread = ktqueue_dequeue(runq);
            if (next_thread)
                break;

            intr_wait();
            intr_disable();
        }

        KASSERT(next_thread->kt_state == KT_RUNNABLE);
        KASSERT(next_thread->kt_proc);

        map_in_core_specific_data(next_thread->kt_ctx.c_pml4);

        uintptr_t mapped_paddr = pt_virt_to_phys_helper(
            next_thread->kt_ctx.c_pml4, (uintptr_t)&next_thread);
        uintptr_t expected_paddr =
            pt_virt_to_phys_helper(pt_get(), (uintptr_t)&next_thread);
        KASSERT(mapped_paddr == expected_paddr);

        curthr = next_thread;
        curthr->kt_state = KT_ON_CPU;
        curproc = curthr->kt_proc;
        context_switch(&curcore.kc_ctx, &curthr->kt_ctx);
    }
}