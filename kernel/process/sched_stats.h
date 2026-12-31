#pragma once

/* What the scheduler (scheduler.c) does, in words and in numbers. */

/* Print a block of lines for each CPU: /proc/sched and the sched command. */
void sched_show(void);

/* Print the same as "cpuN NAME VALUE" lines, for programs: /proc/stat. */
void sched_show_stat(void);
