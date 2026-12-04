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

//PA5 Addition
extern struct sleeplock renamelock;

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

// Is directory 'anc' a proper ancestor of directory 'd'?
// If so, return 1 and set *child to the inum of the child of 'anc'
// on the path down to 'd'. Walks ".." one lock at a time.
// Caller must hold NO inode locks (but must be inside a transaction).
static int
descends(struct inode *anc, struct inode *d, uint *child)
{
  struct inode *cur = idup(d), *up;
  uint prev = 0;

  while(cur->inum != anc->inum){
    if(cur->inum == ROOTINO){
      iput(cur);
      return 0;
    }
    ilock(cur);
    up = dirlookup(cur, "..", 0);
    iunlock(cur);
    prev = cur->inum;
    iput(cur);
    if(up == 0)
      return 0;
    cur = up;
  }
  iput(cur);
  *child = prev;
  return prev != 0;
}

uint64
sys_rename(void)
{
  char old[MAXPATH], new[MAXPATH];
  char oname[DIRSIZ], nname[DIRSIZ];
  struct inode *dp1 = 0, *dp2 = 0, *src = 0, *dst = 0;
  struct dirent de;
  uint off1, off2, offdd, trap = 0;
  int ret = -1, haverl = 0;
  int dp1l = 0, dp2l = 0, srcl = 0, dstl = 0;

  if(argstr(0, old, MAXPATH) < 0 || argstr(1, new, MAXPATH) < 0)
    return -1;

  begin_op();

  if((dp1 = nameiparent(old, oname)) == 0)
    goto out;
  if((dp2 = nameiparent(new, nname)) == 0)
    goto out;

  // reject "." and ".." as final components
  if(namecmp(oname, ".") == 0 || namecmp(oname, "..") == 0 ||
     namecmp(nname, ".") == 0 || namecmp(nname, "..") == 0)
    goto out;

  acquiresleep(&renamelock);
  haverl = 1;

  // Lock the parent directories in a safe order.
  if(dp1 == dp2){
    ilock(dp1); dp1l = 1;
  } else if(descends(dp1, dp2, &trap)){      // dp1 is ancestor: dp1 first
    ilock(dp1); dp1l = 1;
    ilock(dp2); dp2l = 1;
  } else if(descends(dp2, dp1, &trap)){      // dp2 is ancestor: dp2 first
    ilock(dp2); dp2l = 1;
    ilock(dp1); dp1l = 1;
  } else if(dp1->inum < dp2->inum){          // unrelated: any fixed order
    ilock(dp1); dp1l = 1;
    ilock(dp2); dp2l = 1;
  } else {
    ilock(dp2); dp2l = 1;
    ilock(dp1); dp1l = 1;
  }

  // a parent that was removed in the meantime
  if(dp1->nlink < 1 || dp2->nlink < 1)
    goto out;

  // Look up both names; modify nothing yet.
  if((src = dirlookup(dp1, oname, &off1)) == 0)
    goto out;
  dst = dirlookup(dp2, nname, &off2);        // may be 0

  // same inode (same name, or two hard links): success, no change
  if(dst && dst->inum == src->inum){
    ret = 0;
    goto out;
  }

  // moving a dir into its own subtree, or onto one of its own ancestors
  if(trap && (src->inum == trap || (dst && dst->inum == trap)))
    goto out;

  // children are locked after parents; src before dst
  ilock(src); srcl = 1;
  if(dst){ ilock(dst); dstl = 1; }

  if(src->nlink < 1)
    panic("rename: src nlink < 1");

  if(dst){
    if(src->type == T_DIR){
      if(dst->type != T_DIR || !isdirempty(dst))
        goto out;
    } else if(dst->type == T_DIR){
      goto out;
    }
  }

  // ---- all checks passed; now modify ----

  if(dst){
    // replace dst's entry in place
    memset(&de, 0, sizeof(de));
    de.inum = src->inum;
    strncpy(de.name, nname, DIRSIZ);
    if(writei(dp2, 0, (uint64)&de, off2, sizeof(de)) != sizeof(de))
      panic("rename: writei");
  } else {
    // the only step that can fail; nothing has changed before it
    if(dirlink(dp2, nname, src->inum) < 0)
      goto out;
  }

  // erase the old entry
  memset(&de, 0, sizeof(de));
  if(writei(dp1, 0, (uint64)&de, off1, sizeof(de)) != sizeof(de))
    panic("rename: writei");

  // directory moving to a different parent: fix ".." and parent nlinks
  if(src->type == T_DIR && dp1 != dp2){
    struct inode *t = dirlookup(src, "..", &offdd);
    if(t == 0)
      panic("rename: no ..");
    iput(t);
    memset(&de, 0, sizeof(de));
    de.inum = dp2->inum;
    strncpy(de.name, "..", DIRSIZ);
    if(writei(src, 0, (uint64)&de, offdd, sizeof(de)) != sizeof(de))
      panic("rename: writei ..");
    dp1->nlink--;
    dp2->nlink++;
  }

  // the replaced inode loses a link
  if(dst){
    if(dst->type == T_DIR)
      dp2->nlink--;                          // its ".." counted against dp2
    dst->nlink--;
    iupdate(dst);
  }
  iupdate(dp1);
  iupdate(dp2);
  ret = 0;

out:
  if(dst){ if(dstl) iunlockput(dst); else iput(dst); }
  if(src){ if(srcl) iunlockput(src); else iput(src); }
  if(dp2l) iunlock(dp2);
  if(dp1l) iunlock(dp1);
  if(dp2) iput(dp2);
  if(dp1) iput(dp1);
  if(haverl) releasesleep(&renamelock);      // release before end_op
  end_op();
  return ret;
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
  f->append = (omode & O_APPEND) ? 1 : 0; //PA5 Additon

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
