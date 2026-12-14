#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "fs.h"
#include "buf.h"

// Simple logging that allows concurrent FS system calls.
//
// A log transaction contains the updates of multiple FS system
// calls. The logging system only commits when there are
// no FS system calls active. Thus there is never
// any reasoning required about whether a commit might
// write an uncommitted system call's updates to disk.
//
// A system call should call begin_op()/end_op() to mark
// its start and end. Usually begin_op() just increments
// the count of in-progress FS system calls and returns.
// But if it thinks the log is close to running out, it
// sleeps until the last outstanding end_op() commits.
//
// The log is a physical re-do log containing disk blocks.
// The on-disk log format:
//   header block, containing block #s for block A, B, C, ...
//   block A
//   block B
//   block C
//   ...
// Log appends are synchronous.

// Contents of the header block, used for both the on-disk header block
// and to keep track in memory of logged block# before commit.
struct logheader {
  int n;
  int block[LOGBLOCKS];
};

// A negative count identifies the checksummed format; positive counts
// are from older xv6 images. Zero is an empty journal in either format.
struct disklogheader {
  int count;
  int block[LOGBLOCKS];
  uint checksum;
};

struct log {
  struct spinlock lock;
  int start;
  uint end;
  uint fssize;
  int outstanding; // how many FS sys calls are executing.
  int committing;  // in commit(), please wait.
  int dev;
  int ncommit;
  struct logheader lh;
};
struct log log;

static void recover_from_log(void);
static void commit();

void
initlog(int dev, struct superblock *sb)
{
  if (sizeof(struct disklogheader) >= BSIZE)
    panic("initlog: too big logheader");

  initlock(&log.lock, "log");
  if (sb->nlog != LOGBLOCKS + 1 || sb->logstart < 2 ||
      sb->logstart >= sb->size || sb->nlog > sb->size - sb->logstart)
    panic("initlog: invalid journal geometry");
  log.start = sb->logstart;
  log.end = sb->logstart + sb->nlog;
  log.fssize = sb->size;
  log.dev = dev;
  recover_from_log();
}

// Copy committed blocks from log to their home location
static void
install_trans(int recovering)
{
  int tail;

  for (tail = 0; tail < log.lh.n; tail++) {
    if (recovering) {
      printk("recovering tail %d dst %d\n", tail, log.lh.block[tail]);
    }
    struct buf *lbuf = bread(log.dev, log.start + tail + 1); // read log block
    struct buf *dbuf = bread(log.dev, log.lh.block[tail]);   // read dst
    memmove(dbuf->data, lbuf->data, BSIZE); // copy block to dst
    bwrite(dbuf);                           // write dst to disk
    if (recovering == 0)
      bunpin(dbuf);
    brelse(lbuf);
    brelse(dbuf);
  }
}

// FNV-1a over count, destinations and complete logged block images.
static uint
log_hash(uint hash, void *data, uint len)
{
  uchar *bytes = data;
  for (uint i = 0; i < len; i++)
    hash = (hash ^ bytes[i]) * 16777619U;
  return hash;
}

static uint
log_checksum(void)
{
  uint sum = log_hash(2166136261U, &log.lh.n, sizeof(log.lh.n));
  sum = log_hash(sum, log.lh.block, log.lh.n * sizeof(log.lh.block[0]));
  for (int i = 0; i < log.lh.n; i++) {
    struct buf *buf = bread(log.dev, log.start + 1 + i);
    sum = log_hash(sum, buf->data, BSIZE);
    brelse(buf);
  }
  return sum;
}

static void
read_head(void)
{
  struct buf *buf = bread(log.dev, log.start);
  struct disklogheader *disk = (struct disklogheader *)buf->data;
  int count = disk->count;
  uint checksum = disk->checksum;

  if (count < -LOGBLOCKS || count > LOGBLOCKS)
    panic("log: invalid count");

  log.lh.n = count < 0 ? -count : count;
  for (int i = 0; i < log.lh.n; i++) {
    uint block = disk->block[i];
    if (block < log.end || block >= log.fssize)
      panic("log: invalid destination");
    log.lh.block[i] = block;
  }
  brelse(buf);

  // Verify the entire transaction before overwriting any home block.
  if (count < 0 && log_checksum() != checksum)
    panic("log: checksum mismatch");
}

static void
write_head(uint checksum)
{
  struct buf *buf = bread(log.dev, log.start);
  struct disklogheader *disk = (struct disklogheader *)buf->data;
  memset(buf->data, 0, BSIZE);
  disk->count = -log.lh.n;
  for (int i = 0; i < log.lh.n; i++)
    disk->block[i] = log.lh.block[i];
  disk->checksum = checksum;
  bwrite(buf);
  brelse(buf);
}

static void
recover_from_log(void)
{
  read_head();
  if (log.lh.n == 0)
    return;
  install_trans(1);
  virtio_disk_flush();
  log.lh.n = 0;
  write_head(0);
  virtio_disk_flush();
}

// called at the start of each FS system call.
void
begin_op(void)
{
  acquire(&log.lock);
  while (1) {
    if (log.committing) {
      sleep_prepare(&log);
      release(&log.lock);
      sleep();
      acquire(&log.lock);
    } else if (log.lh.n + (log.outstanding + 1) * MAXOPBLOCKS > LOGBLOCKS) {
      // this op might exhaust log space; wait for commit.
      sleep_prepare(&log);
      release(&log.lock);
      sleep();
      acquire(&log.lock);
    } else {
      log.outstanding += 1;
      release(&log.lock);
      break;
    }
  }
}

// called at the end of each FS system call.
// commits if this was the last outstanding operation.
void
end_op(void)
{
  int do_commit = 0;

  acquire(&log.lock);
  log.outstanding -= 1;
  if (log.committing)
    panic("log.committing");
  if (log.outstanding == 0) {
    do_commit = 1;
    log.committing = 1;
  } else {
    // begin_op() may be waiting for log space,
    // and decrementing log.outstanding has decreased
    // the amount of reserved space.
    wakeup(&log);
  }
  release(&log.lock);

  if (do_commit) {
    // call commit w/o holding locks, since not allowed
    // to sleep with locks.
    commit();
    acquire(&log.lock);
    log.committing = 0;
    log.ncommit += 1;
    wakeup(&log);
    release(&log.lock);
  }
}

// Copy modified blocks from cache to log.
static void
write_log(void)
{
  int tail;

  for (tail = 0; tail < log.lh.n; tail++) {
    struct buf *to = bread(log.dev, log.start + tail + 1); // log block
    struct buf *from = bread(log.dev, log.lh.block[tail]); // cache block
    memmove(to->data, from->data, BSIZE);
    bwrite(to); // write the log
    brelse(from);
    brelse(to);
  }
}

#ifdef JOURNAL_CUT_TEST
static int cut_phase;
#endif

// Available only in the test kernel. The test stops the guest at an
// exact durability boundary, then kills QEMU and reboots the same disk.
uint64
sys_journalcut(void)
{
#ifdef JOURNAL_CUT_TEST
  int phase;
  argint(0, &phase);
  if (phase < 1 || phase > 3)
    return -1;
  __atomic_store_n(&cut_phase, phase, __ATOMIC_RELAXED);
  return 0;
#else
  return -1;
#endif
}

static void
journal_checkpoint(int phase)
{
#ifdef JOURNAL_CUT_TEST
  if (__atomic_load_n(&cut_phase, __ATOMIC_RELAXED) == phase)
    panic("journal cut");
#endif
}

static void
commit()
{
  if (log.lh.n > 0) {
    write_log();
    virtio_disk_flush(); // Make payload durable before the commit record.
    journal_checkpoint(1);
    write_head(log_checksum());
    virtio_disk_flush(); // Publish the record before overwriting home blocks.
    journal_checkpoint(2);
    install_trans(0);
    virtio_disk_flush(); // Preserve replay information until homes are durable.
    journal_checkpoint(3);
    log.lh.n = 0;
    write_head(0);
    virtio_disk_flush(); // Complete the clear before reusing journal blocks.
  }
}

// Caller has modified b->data and is done with the buffer.
// Record the block number and pin in the cache by increasing refcnt.
// commit()/write_log() will do the disk write.
//
// log_write() replaces bwrite(); a typical use is:
//   bp = bread(...)
//   modify bp->data[]
//   log_write(bp)
//   brelse(bp)
void
log_write(struct buf *b)
{
  int i;

  acquire(&log.lock);
  if (log.outstanding < 1)
    panic("log_write outside of trans");

  for (i = 0; i < log.lh.n; i++) {
    if (log.lh.block[i] == b->blockno) // log absorption
      break;
  }
  if (i == log.lh.n) { // Add new block to log?
    if (i == LOGBLOCKS)
      panic("too big a transaction");
    log.lh.block[i] = b->blockno;
    bpin(b);
    log.lh.n++;
  }
  release(&log.lock);
}

uint64
sys_sync(void)
{
  acquire(&log.lock);
  if (log.committing || log.outstanding > 0) {
    int n = log.ncommit + 1;
    while (log.ncommit < n) {
      sleep_prepare(&log);
      release(&log.lock);
      sleep();
      acquire(&log.lock);
    }
  }
  release(&log.lock);
  return 0;
}
