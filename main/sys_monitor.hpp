#pragma once

/*
 * Memory / CPU monitor for the FROST Console "Memory & CPU" page.
 *
 * Serial commands (handled by the demo_mode console listener):
 *   FROST SYS ON [period_s]   start (or renew) reporting; period 1-10 s (default 2).
 *                             Reporting stops by itself 30 s after the last ON,
 *                             so a closed Console page never leaves it running.
 *   FROST SYS OFF             stop
 *   FROST SYS ONCE            send one report now
 *
 * One report is a block of lines, all tagged "FROST_SYS:":
 *   BEGIN seq=<n> up_ms=<ms> period_ms=<ms>
 *   MEM name=<internal|psram|dma|exec|rtc> free=<B> total=<B> min=<B> big=<B>
 *   CPU core0=<%> core1=<%> tasks=<n> window_ms=<ms>
 *   TASK name=<s> core=<0|1|-1> prio=<n> state=<c> stack_free=<B> cpu=<%>
 *   APP part=<label> size=<B> flash=<B>
 *   END seq=<n>
 * min = lowest free ever seen by the allocator since boot; big = largest free block.
 * stack_free = the task's stack high-water mark (bytes never used, lowest so far).
 * cpu = share of one core over the last window (core -1 = not pinned).
 */

void sys_monitor_init();

/* Returns true if the line was a FROST SYS command. */
bool sys_monitor_handle_line(const char* line);
