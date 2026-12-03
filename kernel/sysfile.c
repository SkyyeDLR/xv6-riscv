
//
// File-system system calls.
// Mostly argument checking, since we don't trust
// user code, and calls into file.c and fs.c.
//

#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "stat.h"
#include "spinlock.h"
#include "proc.h"
#include "fs.h"
#include "sleeplock.h"
#include "file.h"
#include "fcntl.h"

// Serialize namespace mutations before reserving log space.
static struct sleeplock rename_lock;

void
renameinit(void)
{
  initsleeplock(&rename_lock, "rename");
}

// Fetch the nth word-sized system call argument as a file descriptor
// and return both the descriptor and the corresponding struct file.
static int
argfd(int n, int *pfd, struct file **pf)
{
  int fd;
  struct file *f;

  argint(n, &fd);
  if (fd < 0 || fd >= NOFILE || (f = myproc()->ofile[fd]) == 0)
    return -1;
  if (pfd)
    *pfd = fd;
  if (pf)
    *pf = f;
  return 0;
}

// Allocate a file descriptor for the given file.
// Takes over file reference from caller on success.
static int
fdalloc(struct file *f)
{
  int fd;
  struct proc *p = myproc();

  for (fd = 0; fd < NOFILE; fd++) {
    if (p->ofile[fd] == 0) {
      p->ofile[fd] = f;
      return fd;
    }
  }
  return -1;
}

uint64
sys_dup(void)
{
  struct file *f;
  int fd;

  if (argfd(0, 0, &f) < 0)
    return -1;
  if ((fd = fdalloc(f)) < 0)
    return -1;
  filedup(f);
  return fd;
}

uint64
sys_read(void)
{
  struct file *f;
  int n;
  uint64 p;

  argaddr(1, &p);
  argint(2, &n);
  if (argfd(0, 0, &f) < 0)
    return -1;
  return fileread(f, p, n);
}

uint64
sys_write(void)
{
  struct file *f;
  int n;
  uint64 p;

  argaddr(1, &p);
  argint(2, &n);
  if (argfd(0, 0, &f) < 0)
    return -1;

  return filewrite(f, p, n);
}

uint64
sys_close(void)
{
  int fd;
  struct file *f;

  if (argfd(0, &fd, &f) < 0)
    return -1;
  myproc()->ofile[fd] = 0;
  fileclose(f);
  return 0;
}

uint64
sys_fstat(void)
{
  struct file *f;
  uint64 st;

  argaddr(1, &st);
  if (argfd(0, 0, &f) < 0)
    return -1;
  return filestat(f, st);
}

// Create the path new as a link to the same inode as old.
static uint64
link_locked(void)
{
  char name[DIRSIZ], new[MAXPATH], old[MAXPATH];
  struct inode *dp, *ip;

  if (argstr(0, old, MAXPATH) < 0 ||
      argstr(1, new, MAXPATH) < 0)
    return -1;

  begin_op();

  if ((ip = namei(old)) == 0) {
    end_op();
    return -1;
  }

  ilock(ip);

  if (ip->type == T_DIR) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  if (ip->nlink >= NLINK_MAX) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  ip->nlink++;
  iupdate(ip);
  iunlock(ip);

  if ((dp = nameiparent(new, name)) == 0)
    goto bad;

  ilock(dp);

  // Prevent linking into an orphaned directory.
  if (dp->nlink == 0) {
    iunlockput(dp);
    goto bad;
  }

  if (dp->dev != ip->dev ||
      dirlink(dp, name, ip->inum) < 0) {
    iunlockput(dp);
    goto bad;
  }

  iunlockput(dp);
  iput(ip);

  end_op();

  return 0;

bad:
  ilock(ip);
  ip->nlink--;
  iupdate(ip);
  iunlockput(ip);
  end_op();
  return -1;
}

// Is the directory dp empty except for "." and ".."?
static int
isdirempty(struct inode *dp)
{
  int off;
  struct dirent de;

  for (off = 2 * sizeof(de);
       off < dp->size;
       off += sizeof(de)) {

    if (readi(dp, 0, (uint64)&de,
              off, sizeof(de)) != sizeof(de))
      panic("isdirempty: readi");

    if (de.inum != 0)
      return 0;
  }

  return 1;
}

static uint64
unlink_locked(void)
{
  struct inode *ip, *dp;
  struct dirent de;
  char name[DIRSIZ], path[MAXPATH];
  uint off;

  if (argstr(0, path, MAXPATH) < 0)
    return -1;

  begin_op();

  if ((dp = nameiparent(path, name)) == 0) {
    end_op();
    return -1;
  }

  ilock(dp);

  // Cannot unlink "." or "..".
  if (namecmp(name, ".") == 0 ||
      namecmp(name, "..") == 0)
    goto bad;

  if ((ip = dirlookup(dp, name, &off)) == 0)
    goto bad;

  ilock(ip);

  if (ip->nlink < 1)
    panic("unlink: nlink < 1");

  if (ip->type == T_DIR && !isdirempty(ip)) {
    iunlockput(ip);
    goto bad;
  }

  memset(&de, 0, sizeof(de));

  if (writei(dp, 0, (uint64)&de,
             off, sizeof(de)) != sizeof(de))
    panic("unlink: writei");

  if (ip->type == T_DIR) {
    dp->nlink--;
    iupdate(dp);
  }

  iunlockput(dp);

  ip->nlink--;
  iupdate(ip);
  iunlockput(ip);

  end_op();

  return 0;

bad:
  iunlockput(dp);
  end_op();
  return -1;
}

static struct inode *
create(char *path, short type, short major, short minor)
{
  struct inode *ip, *dp;
  char name[DIRSIZ];

  if ((dp = nameiparent(path, name)) == 0)
    return 0;

  ilock(dp);

  if (dp->nlink == 0) {
    iunlockput(dp);
    return 0;
  }

  // Check maximum directory link count.
  if (type == T_DIR && dp->nlink >= NLINK_MAX) {
    iunlockput(dp);
    return 0;
  }

  if ((ip = dirlookup(dp, name, 0)) != 0) {
    iunlockput(dp);
    ilock(ip);

    if (type == T_FILE &&
        (ip->type == T_FILE || ip->type == T_DEVICE))
      return ip;

    iunlockput(ip);
    return 0;
  }

  if ((ip = ialloc(dp->dev, type)) == 0) {
    iunlockput(dp);
    return 0;
  }

  ilock(ip);

  ip->major = major;
  ip->minor = minor;
  ip->nlink = 1;

  iupdate(ip);

  if (type == T_DIR) {
    // Create "." and ".." entries.
    // Do not increment nlink for ".".
    if (dirlink(ip, ".", ip->inum) < 0 ||
        dirlink(ip, "..", dp->inum) < 0)
      goto fail;
  }

  if (dirlink(dp, name, ip->inum) < 0)
    goto fail;

  if (type == T_DIR) {
    dp->nlink++;
    iupdate(dp);
  }

  iunlockput(dp);

  return ip;

fail:
  ip->nlink = 0;
  iupdate(ip);
  iunlockput(ip);
  iunlockput(dp);
  return 0;
}

static uint64
open_locked(void)
{
  char path[MAXPATH];
  int fd, omode;
  struct file *f;
  struct inode *ip;
  int n;

  argint(1, &omode);

  if ((n = argstr(0, path, MAXPATH)) < 0)
    return -1;

  begin_op();

  if (omode & O_CREATE) {
    ip = create(path, T_FILE, 0, 0);

    if (ip == 0) {
      end_op();
      return -1;
    }
  } else {
    if ((ip = namei(path)) == 0) {
      end_op();
      return -1;
    }

    ilock(ip);

    if (ip->type == T_DIR && omode != O_RDONLY) {
      iunlockput(ip);
      end_op();
      return -1;
    }
  }

  if (ip->type == T_DEVICE &&
      (ip->major < 0 || ip->major >= NDEV)) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  if ((f = filealloc()) == 0 ||
      (fd = fdalloc(f)) < 0) {

    if (f)
      fileclose(f);

    iunlockput(ip);
    end_op();
    return -1;
  }

  if (ip->type == T_DEVICE) {
    f->type = FD_DEVICE;
    f->major = ip->major;
  } else {
    f->type = FD_INODE;
    f->off = 0;
  }

  f->ip = ip;
  f->readable = !(omode & O_WRONLY);
  f->writable = (omode & O_WRONLY) ||
                (omode & O_RDWR);

  // Task 1: O_APPEND implementation.
  f->append = (omode & O_APPEND) != 0;

  if ((omode & O_TRUNC) && ip->type == T_FILE) {
    itrunc(ip);
  }

  iunlock(ip);
  end_op();

  return fd;
}

static uint64
mkdir_locked(void)
{
  char path[MAXPATH];
  struct inode *ip;

  begin_op();

  if (argstr(0, path, MAXPATH) < 0 ||
      (ip = create(path, T_DIR, 0, 0)) == 0) {
    end_op();
    return -1;
  }

  iunlockput(ip);
  end_op();

  return 0;
}

static uint64
mknod_locked(void)
{
  struct inode *ip;
  char path[MAXPATH];
  int major, minor;

  begin_op();

  argint(1, &major);
  argint(2, &minor);

  if (argstr(0, path, MAXPATH) < 0 ||
      (ip = create(path, T_DEVICE,
                   major, minor)) == 0) {
    end_op();
    return -1;
  }

  iunlockput(ip);
  end_op();

  return 0;
}

uint64
sys_chdir(void)
{
  char path[MAXPATH];
  struct inode *ip;
  struct proc *p = myproc();

  begin_op();

  if (argstr(0, path, MAXPATH) < 0 ||
      (ip = namei(path)) == 0) {
    end_op();
    return -1;
  }

  ilock(ip);

  if (ip->type != T_DIR) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  iunlock(ip);
  iput(p->cwd);
  end_op();

  p->cwd = ip;

  return 0;
}

uint64
sys_exec(void)
{
  char path[MAXPATH], *argv[MAXARG];
  int i;
  uint64 uargv, uarg;

  argaddr(1, &uargv);

  if (argstr(0, path, MAXPATH) < 0) {
    return -1;
  }

  memset(argv, 0, sizeof(argv));

  for (i = 0;; i++) {
    if (i >= NELEM(argv)) {
      goto bad;
    }

    if (fetchaddr(uargv + sizeof(uint64) * i,
                  (uint64 *)&uarg) < 0) {
      goto bad;
    }

    if (uarg == 0) {
      argv[i] = 0;
      break;
    }

    argv[i] = kalloc();

    if (argv[i] == 0)
      goto bad;

    if (fetchstr(uarg, argv[i], PGSIZE) < 0)
      goto bad;
  }

  int ret = kexec(path, argv);

  for (i = 0; i < NELEM(argv) && argv[i] != 0; i++)
    kfree(argv[i]);

  return ret;

bad:
  for (i = 0; i < NELEM(argv) && argv[i] != 0; i++)
    kfree(argv[i]);

  return -1;
}

uint64
sys_pipe(void)
{
  uint64 fdarray;
  struct file *rf, *wf;
  int fd0, fd1;
  struct proc *p = myproc();

  argaddr(0, &fdarray);

  if (pipealloc(&rf, &wf) < 0)
    return -1;

  fd0 = -1;

  if ((fd0 = fdalloc(rf)) < 0 ||
      (fd1 = fdalloc(wf)) < 0) {

    if (fd0 >= 0)
      p->ofile[fd0] = 0;

    fileclose(rf);
    fileclose(wf);

    return -1;
  }

  if (copyout(p->pagetable, p->sz,
              fdarray, (char *)&fd0,
              sizeof(fd0)) < 0 ||

      copyout(p->pagetable, p->sz,
              fdarray + sizeof(fd0),
              (char *)&fd1,
              sizeof(fd1)) < 0) {

    p->ofile[fd0] = 0;
    p->ofile[fd1] = 0;

    fileclose(rf);
    fileclose(wf);

    return -1;
  }

  return 0;
}

// Serialize filesystem namespace operations.

uint64
sys_link(void)
{
  acquiresleep(&rename_lock);

  uint64 r = link_locked();

  releasesleep(&rename_lock);

  return r;
}

uint64
sys_unlink(void)
{
  acquiresleep(&rename_lock);

  uint64 r = unlink_locked();

  releasesleep(&rename_lock);

  return r;
}

uint64
sys_open(void)
{
  acquiresleep(&rename_lock);

  uint64 r = open_locked();

  releasesleep(&rename_lock);

  return r;
}

uint64
sys_mkdir(void)
{
  acquiresleep(&rename_lock);

  uint64 r = mkdir_locked();

  releasesleep(&rename_lock);

  return r;
}

uint64
sys_mknod(void)
{
  acquiresleep(&rename_lock);

  uint64 r = mknod_locked();

  releasesleep(&rename_lock);

  return r;
}

// ------------------------------------------------------
// Task 2: Atomic Rename
// ------------------------------------------------------

// Check whether target_inum is an ancestor of dir.
// Called with the namespace lock held and no inode locks.
static int
is_ancestor(struct inode *dir, uint target_inum)
{
  struct inode *curr = idup(dir);
  struct inode *parent;

  for (;;) {
    ilock(curr);

    if (curr->inum == target_inum) {
      iunlockput(curr);
      return 1;
    }

    if (curr->inum == ROOTINO) {
      iunlockput(curr);
      return 0;
    }

    parent = dirlookup(curr, "..", 0);

    iunlockput(curr);

    if (parent == 0)
      return 1;

    curr = parent;
  }
}

uint64
sys_rename(void)
{
  char oldpath[MAXPATH], newpath[MAXPATH];
  char oldname[DIRSIZ], newname[DIRSIZ];

  struct inode *dp_old = 0;
  struct inode *dp_new = 0;

  struct inode *ip_old = 0;
  struct inode *ip_new = 0;

  uint off_old;
  uint off_new;
  uint off_dotdot = 0;

  int r = -1;
  int parents_locked = 0;
  int old_locked = 0;
  int new_locked = 0;

  struct dirent de;

  // Retrieve and validate both paths.
  if (argstr(0, oldpath, MAXPATH) < 0 ||
      argstr(1, newpath, MAXPATH) < 0 ||
      !oldpath[0] || !newpath[0])
    return -1;

  // Acquire the namespace lock before starting
  // the filesystem transaction.
  acquiresleep(&rename_lock);

  begin_op();

  // Resolve both parent directories.
  dp_old = nameiparent(oldpath, oldname);
  dp_new = nameiparent(newpath, newname);

  if (!dp_old || !dp_new ||
      dp_old->dev != dp_new->dev)
    goto done;

  // Reject "." and ".." as source or destination.
  if (namecmp(oldname, ".") == 0 ||
      namecmp(oldname, "..") == 0 ||
      namecmp(newname, ".") == 0 ||
      namecmp(newname, "..") == 0)
    goto done;

  // Look up the source inode.
  ilock(dp_old);

  if (dp_old->nlink != 0)
    ip_old = dirlookup(dp_old, oldname, &off_old);

  iunlock(dp_old);

  if (!ip_old)
    goto done;

  // Look up the destination inode.
  ilock(dp_new);

  int live = dp_new->nlink != 0;

  if (live)
    ip_new = dirlookup(dp_new, newname, &off_new);

  iunlock(dp_new);

  if (!live)
    goto done;

  // Same inode: successful no-op.
  if (ip_old == ip_new) {
    r = 0;
    goto done;
  }

  // Prevent directory cycles and ancestor replacement.
  if (is_ancestor(dp_new, ip_old->inum) ||
      (ip_new && is_ancestor(dp_old, ip_new->inum)))
    goto done;

  // Prevent locking the same inode more than once.
  if (ip_old == dp_old ||
      ip_old == dp_new ||
      ip_new == dp_old ||
      ip_new == dp_new)
    goto done;

  // Lock parents before children.
  // Other namespace writers are excluded by rename_lock.
  ilock(dp_old);

  if (dp_new != dp_old)
    ilock(dp_new);

  parents_locked = 1;

  ilock(ip_old);
  old_locked = 1;

  if (ip_new) {
    ilock(ip_new);
    new_locked = 1;
  }

  // Reject file-to-directory and directory-to-file renames.
  if (ip_new &&
      ((ip_old->type == T_DIR) !=
       (ip_new->type == T_DIR)))
    goto done;

  // An existing destination directory must be empty.
  if (ip_new &&
      ip_new->type == T_DIR &&
      !isdirempty(ip_new))
    goto done;

  // Validate cross-directory directory moves.
  if (ip_old->type == T_DIR && dp_old != dp_new) {

    if (!ip_new && dp_new->nlink >= NLINK_MAX)
      goto done;

    // The second directory entry is "..".
    off_dotdot = sizeof(struct dirent);

    if (readi(ip_old, 0, (uint64)&de,
              off_dotdot, sizeof(de)) != sizeof(de) ||
        namecmp(de.name, "..") != 0 ||
        de.inum != dp_old->inum)
      goto done;
  }

  // All validation is complete.
  // Add the new entry before removing the original.

  if (ip_new) {

    // Replace the existing destination entry.
    memset(&de, 0, sizeof(de));

    strncpy(de.name, newname, DIRSIZ);
    de.inum = ip_old->inum;

    if (writei(dp_new, 0, (uint64)&de,
               off_new, sizeof(de)) != sizeof(de))
      panic("rename: overwrite new");

    // The replaced inode loses one link.
    ip_new->nlink--;
    iupdate(ip_new);

    // Removing a directory reduces its parent's nlink.
    if (ip_new->type == T_DIR) {
      dp_new->nlink--;
      iupdate(dp_new);
    }

  } else {

    // Destination does not exist.
    if (dirlink(dp_new, newname, ip_old->inum) < 0)
      goto done;
  }

  // Remove the original directory entry.
  memset(&de, 0, sizeof(de));

  if (writei(dp_old, 0, (uint64)&de,
             off_old, sizeof(de)) != sizeof(de))
    panic("rename: remove old");

  // Update ".." when moving a directory to a new parent.
  if (ip_old->type == T_DIR && dp_old != dp_new) {

    memset(&de, 0, sizeof(de));

    strncpy(de.name, "..", DIRSIZ);
    de.inum = dp_new->inum;

    if (writei(ip_old, 0, (uint64)&de,
               off_dotdot, sizeof(de)) != sizeof(de))
      panic("rename: update ..");

    // Update the link counts of both parents.
    dp_old->nlink--;
    dp_new->nlink++;

    iupdate(dp_old);
    iupdate(dp_new);
  }

  // Rename completed successfully.
  r = 0;

done:

  // Release child inode locks.
  if (new_locked)
    iunlock(ip_new);

  if (old_locked)
    iunlock(ip_old);

  // Release parent inode locks.
  if (parents_locked) {
    if (dp_new != dp_old)
      iunlock(dp_new);

    iunlock(dp_old);
  }

  // Release inode references.
  if (ip_new)
    iput(ip_new);

  if (ip_old)
    iput(ip_old);

  // Both nameiparent calls acquired references,
  // even when they returned the same parent inode.
  if (dp_new)
    iput(dp_new);

  if (dp_old)
    iput(dp_old);

  // Finish the single atomic filesystem transaction.
  end_op();

  releasesleep(&rename_lock);

  return r;
}
