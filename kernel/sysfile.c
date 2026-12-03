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
  uint64 st; // user pointer to struct stat

  argaddr(1, &st);
  if (argfd(0, 0, &f) < 0)
    return -1;
  return filestat(f, st);
}

// Create the path new as a link to the same inode as old.
uint64
sys_link(void)
{
  char name[DIRSIZ], new[MAXPATH], old[MAXPATH];
  struct inode *dp, *ip;

  if (argstr(0, old, MAXPATH) < 0 || argstr(1, new, MAXPATH) < 0)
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
  // dp may have been unlinked while we resolved it; linking into an
  // orphaned directory leaks ip (itrunc discards the record without
  // dropping ip->nlink).  create() has the same guard.
  if (dp->nlink == 0) {
    iunlockput(dp);
    goto bad;
  }
  if (dp->dev != ip->dev || dirlink(dp, name, ip->inum) < 0) {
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

// Is the directory dp empty except for "." and ".." ?
static int
isdirempty(struct inode *dp)
{
  int off;
  struct dirent de;

  for (off = 2 * sizeof(de); off < dp->size; off += sizeof(de)) {
    if (readi(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
      panic("isdirempty: readi");
    if (de.inum != 0)
      return 0;
  }
  return 1;
}

uint64
sys_unlink(void)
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
  if (namecmp(name, ".") == 0 || namecmp(name, "..") == 0)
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
  if (writei(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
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

  // a new directory's ".." would push dp->nlink past its maximum
  if (type == T_DIR && dp->nlink >= NLINK_MAX) {
    iunlockput(dp);
    return 0;
  }

  if ((ip = dirlookup(dp, name, 0)) != 0) {
    iunlockput(dp);
    ilock(ip);
    if (type == T_FILE && (ip->type == T_FILE || ip->type == T_DEVICE))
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

  if (type == T_DIR) { // Create . and .. entries.
    // No ip->nlink++ for ".": avoid cyclic ref count.
    if (dirlink(ip, ".", ip->inum) < 0 || dirlink(ip, "..", dp->inum) < 0)
      goto fail;
  }

  if (dirlink(dp, name, ip->inum) < 0)
    goto fail;

  if (type == T_DIR) {
    // now that success is guaranteed:
    dp->nlink++; // for ".."
    iupdate(dp);
  }

  iunlockput(dp);

  return ip;

fail:
  // something went wrong. de-allocate ip.
  ip->nlink = 0;
  iupdate(ip);
  iunlockput(ip);
  iunlockput(dp);
  return 0;
}

uint64
sys_open(void)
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

  if (ip->type == T_DEVICE && (ip->major < 0 || ip->major >= NDEV)) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  if ((f = filealloc()) == 0 || (fd = fdalloc(f)) < 0) {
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
  f->writable = (omode & O_WRONLY) || (omode & O_RDWR);
  f->append = (omode & O_APPEND) != 0; // Task 1 PA5

  if ((omode & O_TRUNC) && ip->type == T_FILE) {
    itrunc(ip);
  }

  iunlock(ip);
  end_op();

  return fd;
}

uint64
sys_mkdir(void)
{
  char path[MAXPATH];
  struct inode *ip;

  begin_op();
  if (argstr(0, path, MAXPATH) < 0 || (ip = create(path, T_DIR, 0, 0)) == 0) {
    end_op();
    return -1;
  }
  iunlockput(ip);
  end_op();
  return 0;
}

uint64
sys_mknod(void)
{
  struct inode *ip;
  char path[MAXPATH];
  int major, minor;

  begin_op();
  argint(1, &major);
  argint(2, &minor);
  if ((argstr(0, path, MAXPATH)) < 0 ||
      (ip = create(path, T_DEVICE, major, minor)) == 0) {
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
  if (argstr(0, path, MAXPATH) < 0 || (ip = namei(path)) == 0) {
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
    if (fetchaddr(uargv + sizeof(uint64) * i, (uint64 *)&uarg) < 0) {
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
  uint64 fdarray; // user pointer to array of two integers
  struct file *rf, *wf;
  int fd0, fd1;
  struct proc *p = myproc();

  argaddr(0, &fdarray);
  if (pipealloc(&rf, &wf) < 0)
    return -1;
  fd0 = -1;
  if ((fd0 = fdalloc(rf)) < 0 || (fd1 = fdalloc(wf)) < 0) {
    if (fd0 >= 0)
      p->ofile[fd0] = 0;
    fileclose(rf);
    fileclose(wf);
    return -1;
  }
  if (copyout(p->pagetable, p->sz, fdarray, (char *)&fd0, sizeof(fd0)) < 0 ||
      copyout(p->pagetable, p->sz, fdarray + sizeof(fd0), (char *)&fd1,
              sizeof(fd1)) < 0) {
    p->ofile[fd0] = 0;
    p->ofile[fd1] = 0;
    fileclose(rf);
    fileclose(wf);
    return -1;
  }
  return 0;
}

// ---------------------------------------------------------------- rename

// Serializes renames. While a rename holds it, no other rename can
// move a directory, so the ".." walks in isancestor() stay true until
// the rename finishes. (create and unlink only add or remove leaves;
// they never change which directory is inside which.)
// Lock order: renamelock, then begin_op, then inode locks.
// It is taken before begin_op, so a rename waiting for it holds no log
// space and can't delay other renames' transactions. The holder may
// wait in begin_op, but only for non-rename operations, which never
// wait for renamelock.
static struct sleeplock renamelock = {
  .lk = {.name = "renamelock"},
  .name = "renamelock",
};

// Return 1 if directory a is directory d or one of d's ancestors.
// Walks ".." from d toward the root holding one inode lock at a time,
// like namex. Caller holds renamelock and no inode locks.
static int
isancestor(struct inode *a, struct inode *d)
{
  struct inode *ip, *next;

  ip = idup(d);
  for (;;) {
    if (ip == a) {
      iput(ip);
      return 1;
    }
    if (ip->inum == ROOTINO) {
      iput(ip);
      return 0;
    }
    ilock(ip);
    if (ip->type != T_DIR || ip->nlink == 0) {
      // d was unlinked, so it is no longer in the tree. sys_rename
      // rejects that case itself once it holds the locks.
      iunlockput(ip);
      return 0;
    }
    next = dirlookup(ip, "..", 0);
    iunlockput(ip);
    if (next == 0)
      return 0;
    ip = next;
  }
}

uint64
sys_rename(void)
{
  char old[MAXPATH], new[MAXPATH], oname[DIRSIZ], nname[DIRSIZ];
  struct inode *odp = 0, *ndp = 0; // parent directories of old and new
  struct inode *ip = 0;            // the inode being renamed
  struct inode *ptp = 0;           // what new named before locking
  struct inode *tp = 0;            // what new names under the locks
  struct inode *first = 0, *second = 0, *x;
  struct dirent de;
  uint ooff = 0, noff = 0, off = 0;
  int isdir = 0, r = -1;
  int plocked = 0, ilocked = 0, tlocked = 0;

  if (argstr(0, old, MAXPATH) < 0 || argstr(1, new, MAXPATH) < 0)
    return -1;

  // One rename at a time, from its first lookup through its commit.
  acquiresleep(&renamelock);
  begin_op(); // one transaction for the whole rename: crash-atomic

  // Resolve both parents (no inode locks held yet).
  if ((odp = nameiparent(old, oname)) == 0 ||
      (ndp = nameiparent(new, nname)) == 0)
    goto out;
  if (namecmp(oname, ".") == 0 || namecmp(oname, "..") == 0 ||
      namecmp(nname, ".") == 0 || namecmp(nname, "..") == 0)
    goto out;

  // ---- Phase 1: look up and check, holding one inode lock at a time.
  ilock(odp);
  ip = dirlookup(odp, oname, 0);
  iunlock(odp);
  if (ip == 0) // old doesn't exist
    goto out;
  ilock(ndp);
  ptp = dirlookup(ndp, nname, 0);
  iunlock(ndp);
  if (ptp == ip) { // same name or two hard links: success, no change
    r = 0;
    goto out;
  }
  ilock(ip);
  isdir = (ip->type == T_DIR);
  iunlock(ip);
  if (ptp) {
    // Reject a type mismatch or a non-empty target now, before we hold
    // two locks. Such a target can be an ancestor of odp (as in
    // rename("d/e/f", "d")), and locking it after odp would break the
    // parent-before-child rule and could deadlock.
    ilock(ptp);
    int bad = (ptp->type == T_DIR) != isdir || (isdir && !isdirempty(ptp));
    iunlock(ptp);
    if (bad)
      goto out;
  }
  // A directory may not move into its own subtree: that would cut a
  // cycle off from /.
  if (isdir && isancestor(ip, ndp))
    goto out;

  // ---- Phase 2: lock the parents, ancestor first, then the children.
  first = odp;
  if (ndp != odp) {
    if (isancestor(ndp, odp)) {
      first = ndp;
      second = odp;
    } else {
      second = ndp; // odp is ndp's ancestor, or they're unrelated
    }
  }
  ilock(first);
  if (second)
    ilock(second);
  plocked = 1;

  // Repeat the lookups under the locks: another process may have
  // unlinked, created or linked either name since phase 1.
  if (odp->nlink == 0 || ndp->nlink == 0) // a parent was unlinked
    goto out;
  x = dirlookup(odp, oname, &ooff);
  if (x != ip) { // old was removed or replaced
    if (x)
      iput(x);
    goto out;
  }
  iput(x); // drop the extra reference; we still hold ip
  tp = dirlookup(ndp, nname, &noff);
  if (tp == ip) { // a hard link to old appeared: same-inode no-op
    r = 0;
    goto out;
  }
  if (tp == odp || tp == ndp) // ruled out above; never lock twice
    goto out;
  ilock(ip);
  ilocked = 1;
  if (tp) {
    ilock(tp);
    tlocked = 1;
    if ((tp->type == T_DIR) != isdir || (isdir && !isdirempty(tp)))
      goto out;
  }
  // Moving a directory to a new parent adds one link (its "..") to ndp.
  if (isdir && odp != ndp && tp == 0 && ndp->nlink >= NLINK_MAX)
    goto out;

  // ---- Phase 3: every check passed; now modify.
  if (tp == 0) {
    // Add the new name first: it's the only step that can fail (no
    // free disk block), and if it does, nothing has changed yet.
    if (dirlink(ndp, nname, ip->inum) < 0)
      goto out;
  } else {
    // new exists: point its entry at ip in place, so the name new
    // never disappears.
    memset(&de, 0, sizeof(de));
    de.inum = ip->inum;
    strncpy(de.name, nname, DIRSIZ);
    if (writei(ndp, 0, (uint64)&de, noff, sizeof(de)) != sizeof(de))
      panic("rename: writei new");
    tp->nlink--; // the replaced inode lost a name
    iupdate(tp);
    if (tp->type == T_DIR) { // its ".." no longer links to ndp
      ndp->nlink--;
      iupdate(ndp);
    }
  }

  // Remove the old name.
  memset(&de, 0, sizeof(de));
  if (writei(odp, 0, (uint64)&de, ooff, sizeof(de)) != sizeof(de))
    panic("rename: writei old");

  if (isdir && odp != ndp) {
    // The moved directory's ".." now names its new parent.
    if ((x = dirlookup(ip, "..", &off)) == 0)
      panic("rename: no ..");
    iput(x);
    memset(&de, 0, sizeof(de));
    de.inum = ndp->inum;
    strncpy(de.name, "..", DIRSIZ);
    if (writei(ip, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
      panic("rename: writei ..");
    odp->nlink--;
    iupdate(odp);
    ndp->nlink++;
    iupdate(ndp);
  }
  // ip->nlink doesn't change: one name removed, one added.
  r = 0;

out:
  if (tlocked)
    iunlock(tp);
  if (ilocked)
    iunlock(ip);
  if (plocked) {
    iunlock(first);
    if (second)
      iunlock(second);
  }
  // iput can free a replaced inode that has no links and no open fds.
  // Those writes must be in this same transaction, so before end_op.
  if (tp)
    iput(tp);
  if (ptp)
    iput(ptp);
  if (ip)
    iput(ip);
  if (ndp)
    iput(ndp);
  if (odp)
    iput(odp);
  end_op();
  releasesleep(&renamelock);
  return r;
}
