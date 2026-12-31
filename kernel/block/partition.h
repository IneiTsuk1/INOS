#pragma once

/* Find the partitions on `disk` and add each one as a block device of its own. */
struct blockdev;
void partition_scan(struct blockdev *disk);
