// renametest: extra rename tests that go beyond fstest.
// Run from / (the root directory).
//
// usage: renametest              run all tests
//        renametest <prefix>     run tests whose name starts with <prefix>
//                                (e.g. "renametest edge", "leak", "race")
//        renametest crashloop    rename forever; used by renamecrash.py,
//                                which kills QEMU in the middle
//        renametest crashcheck   after the crash and a reboot, check that
//                                every rename either happened or didn't

#include "kernel/types.h"
#include "kernel/stat.h"
#include "kernel/fcntl.h"
#include "kernel/fs.h"
#include "user/user.h"

static int failures;
static char *curtest;

#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      printf("  FAIL %s: line %d: %s\n", curtest, __LINE__, #cond);    \
      failures++;                                                      \
      return;                                                          \
    }                                                                  \
  } while (0)

// ---------------------------------------------------------------- helpers

static int
hasprefix(char *s, char *prefix)
{
  while (*prefix)
    if (*s++ != *prefix++)
      return 0;
  return 1;
}

static int
mkfile(char *path, char *data)
{
  int fd = open(path, O_CREATE | O_TRUNC | O_RDWR);
  if (fd < 0)
    return -1;
  int n = strlen(data);
  if (write(fd, data, n) != n) {
    close(fd);
    return -1;
  }
  close(fd);
  return 0;
}

static int
readall(char *path, char *buf, int max)
{
  int fd = open(path, O_RDONLY);
  if (fd < 0)
    return -1;
  int n = 0, r;
  while (n < max && (r = read(fd, buf + n, max - n)) > 0)
    n += r;
  close(fd);
  if (n < max)
    buf[n] = 0;
  return n;
}

static uint
inum(char *path)
{
  struct stat st;
  if (stat(path, &st) < 0)
    return 0;
  return st.ino;
}

static int
nlink(char *path)
{
  struct stat st;
  if (stat(path, &st) < 0)
    return -1;
  return st.nlink;
}

static int
exists(char *path)
{
  return inum(path) != 0;
}

static int
isdir(char *path)
{
  struct stat st;
  return stat(path, &st) == 0 && st.type == T_DIR;
}

// buf = a + "/" + b
static char *
pj(char *buf, char *a, char *b)
{
  strcpy(buf, a);
  int n = strlen(buf);
  buf[n] = '/';
  strcpy(buf + n + 1, b);
  return buf;
}

static uint rngstate;

static uint
rnd(uint n)
{
  rngstate = rngstate * 1103515245 + 12345;
  return (rngstate >> 16) % n;
}

// Walk the tree under path (a directory whose parent has inode number
// parentinum) and check the invariants rename must keep:
//   - every directory's ".." names its real parent
//   - every directory's nlink is 1 + its number of subdirectories
//     (xv6 doesn't count ".")
//   - every file has nlink 1 (none of these tests uses link)
// Adds the directories it finds to *ndirs and the files whose names
// start with 'F' to *nF. Returns 0 if everything holds, else -1.
// Kept shallow: xv6 user stacks are one page.
static int
checktree(char *path, uint parentinum, int depth, int *ndirs, int *nF)
{
  char buf[64], name[DIRSIZ + 1];
  struct dirent de;
  struct stat st;
  int fd, subdirs = 0, ok = 0;

  if (depth > 8) {
    printf("  checktree: %s is too deep (cycle?)\n", path);
    return -1;
  }
  if (stat(path, &st) < 0) {
    printf("  checktree: stat %s failed\n", path);
    return -1;
  }
  uint me = st.ino;
  int links = st.nlink;
  (*ndirs)++;
  pj(buf, path, "..");
  if (inum(buf) != parentinum) {
    printf("  checktree: %s/.. is inode %d, want %d\n", path, inum(buf),
           parentinum);
    ok = -1;
  }
  if ((fd = open(path, O_RDONLY)) < 0) {
    printf("  checktree: open %s failed\n", path);
    return -1;
  }
  while (read(fd, &de, sizeof(de)) == sizeof(de)) {
    if (de.inum == 0)
      continue;
    memmove(name, de.name, DIRSIZ);
    name[DIRSIZ] = 0;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
      continue;
    if (strlen(path) + strlen(name) + 2 > sizeof(buf)) {
      printf("  checktree: path too long under %s\n", path);
      ok = -1;
      continue;
    }
    pj(buf, path, name);
    if (stat(buf, &st) < 0) {
      printf("  checktree: stat %s failed\n", buf);
      ok = -1;
      continue;
    }
    if (st.type == T_DIR) {
      subdirs++;
      if (checktree(buf, me, depth + 1, ndirs, nF) < 0)
        ok = -1;
    } else {
      if (name[0] == 'F')
        (*nF)++;
      if (st.nlink != 1) {
        printf("  checktree: file %s has nlink %d, want 1\n", buf,
               st.nlink);
        ok = -1;
      }
    }
  }
  close(fd);
  if (links != 1 + subdirs) {
    printf("  checktree: %s has nlink %d, want %d\n", path, links,
           1 + subdirs);
    ok = -1;
  }
  return ok;
}

// Remove path and everything under it (best effort, for cleanup).
static void
rmtree(char *path, int depth)
{
  char buf[64], name[DIRSIZ + 1];
  struct dirent de;
  int fd;

  if (depth > 8 || !isdir(path)) {
    unlink(path);
    return;
  }
  if ((fd = open(path, O_RDONLY)) >= 0) {
    while (read(fd, &de, sizeof(de)) == sizeof(de)) {
      if (de.inum == 0)
        continue;
      memmove(name, de.name, DIRSIZ);
      name[DIRSIZ] = 0;
      if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        continue;
      if (strlen(path) + strlen(name) + 2 <= sizeof(buf))
        rmtree(pj(buf, path, name), depth + 1);
    }
    close(fd);
  }
  unlink(path);
}

// Run "mv a b" as its own process; return its exit status.
static int
runmv(char *a, char *b)
{
  char *argv[] = {"mv", a, b, 0};
  int pid = fork();
  if (pid == 0) {
    close(2); // keep mv's error messages out of the test output
    exec("/mv", argv);
    exit(2); // exec failed
  }
  int st = -1;
  wait(&st);
  return st;
}

// Wait for n children; return 1 if all exited with status 0.
static int
waitall(int n)
{
  int st, ok = 1;
  for (int i = 0; i < n; i++) {
    wait(&st);
    if (st != 0)
      ok = 0;
  }
  return ok;
}

// ---------------------------------------------------------- edge cases

static void
edge_badnames(void)
{
  // Names that must be refused, and that must change nothing.
  CHECK(mkdir("rt_d") == 0 && mkfile("rt_f", "x") == 0);
  uint d = inum("rt_d"), f = inum("rt_f");
  CHECK(rename("rt_d/..", "rt_x") == -1); // old ends in ..
  CHECK(rename("rt_d/.", "rt_x") == -1);  // old ends in .
  CHECK(rename("rt_f", "rt_d/.") == -1);
  CHECK(rename("rt_f", "rt_d/..") == -1);
  CHECK(rename("", "rt_x") == -1);
  CHECK(rename("rt_f", "") == -1);
  CHECK(rename("/", "rt_x") == -1);
  CHECK(rename("rt_f", "/") == -1);
  CHECK(rename("rt_f", "rt_f/x") == -1); // new's parent is a file
  CHECK(rename("rt_f/x", "rt_y") == -1); // old's parent is a file
  CHECK(!exists("rt_x") && !exists("rt_y"));
  CHECK(inum("rt_d") == d && nlink("rt_d") == 1);
  CHECK(inum("rt_f") == f && nlink("rt_f") == 1);
  CHECK(unlink("rt_f") == 0 && unlink("rt_d") == 0);
}

static void
edge_crossdir_replace(void)
{
  // A file replaces a file in a different directory.
  char buf[16];
  CHECK(mkdir("rt_d1") == 0 && mkdir("rt_d2") == 0);
  CHECK(mkfile("rt_d1/a", "new") == 0 && mkfile("rt_d2/b", "old") == 0);
  uint ia = inum("rt_d1/a");
  CHECK(rename("rt_d1/a", "rt_d2/b") == 0);
  CHECK(!exists("rt_d1/a"));
  CHECK(inum("rt_d2/b") == ia && nlink("rt_d2/b") == 1);
  CHECK(readall("rt_d2/b", buf, sizeof(buf)) == 3 && strcmp(buf, "new") == 0);
  CHECK(nlink("rt_d1") == 1 && nlink("rt_d2") == 1);
  CHECK(unlink("rt_d2/b") == 0 && unlink("rt_d1") == 0 && unlink("rt_d2") == 0);
}

static void
edge_crossdir_dirreplace(void)
{
  // A directory replaces an empty directory under a different parent.
  char buf[16];
  CHECK(mkdir("rt_p1") == 0 && mkdir("rt_p2") == 0);
  CHECK(mkdir("rt_p1/s") == 0 && mkfile("rt_p1/s/f", "inside") == 0);
  CHECK(mkdir("rt_p2/t") == 0);
  uint is = inum("rt_p1/s");
  CHECK(nlink("rt_p1") == 2 && nlink("rt_p2") == 2);
  CHECK(rename("rt_p1/s", "rt_p2/t") == 0);
  CHECK(inum("rt_p2/t") == is);
  CHECK(inum("rt_p2/t/..") == inum("rt_p2")); // ".." updated
  CHECK(nlink("rt_p1") == 1); // lost s's ".."
  CHECK(nlink("rt_p2") == 2); // lost old t's "..", gained s's
  CHECK(nlink("rt_p2/t") == 1);
  CHECK(readall("rt_p2/t/f", buf, sizeof(buf)) == 6);
  CHECK(!exists("rt_p1/s"));
  CHECK(unlink("rt_p2/t/f") == 0 && unlink("rt_p2/t") == 0);
  CHECK(unlink("rt_p1") == 0 && unlink("rt_p2") == 0);
}

static void
edge_longname(void)
{
  // A 14-character name fills a directory entry with no NUL at the end.
  char buf[16];
  char *n14 = "rt_abcdefghijk";
  CHECK(strlen(n14) == DIRSIZ);
  CHECK(mkfile("rt_ln", "long") == 0);
  uint i1 = inum("rt_ln");
  CHECK(rename("rt_ln", n14) == 0);
  CHECK(inum(n14) == i1 && readall(n14, buf, sizeof(buf)) == 4);
  // replace the 14-character name in place
  CHECK(mkfile("rt_ln2", "two") == 0);
  uint i2 = inum("rt_ln2");
  CHECK(rename("rt_ln2", n14) == 0);
  CHECK(inum(n14) == i2 && nlink(n14) == 1);
  CHECK(readall(n14, buf, sizeof(buf)) == 3 && strcmp(buf, "two") == 0);
  CHECK(rename(n14, "rt_ln") == 0);
  CHECK(!exists(n14) && inum("rt_ln") == i2);
  CHECK(unlink("rt_ln") == 0);
}

static void
edge_openfd(void)
{
  // An open descriptor follows the inode, not the name.
  char buf[16];
  struct stat st;
  CHECK(mkdir("rt_o") == 0 && mkfile("rt_of", "") == 0);
  int fd = open("rt_of", O_RDWR);
  CHECK(fd >= 0);
  CHECK(rename("rt_of", "rt_o/moved") == 0);
  CHECK(write(fd, "abc", 3) == 3);
  CHECK(fstat(fd, &st) == 0 && st.ino == inum("rt_o/moved"));
  close(fd);
  CHECK(readall("rt_o/moved", buf, sizeof(buf)) == 3 && strcmp(buf, "abc") == 0);
  CHECK(unlink("rt_o/moved") == 0 && unlink("rt_o") == 0);
}

static void
edge_cwd_moved(void)
{
  // Move the directory that contains our working directory.
  char buf[16];
  uint home = inum(".");
  CHECK(mkdir("rt_A") == 0 && mkdir("rt_A/B") == 0 && mkdir("rt_C") == 0);
  uint ia = inum("rt_A"), ic = inum("rt_C");
  CHECK(chdir("rt_A/B") == 0);
  int r = rename("../../rt_A", "../../rt_C/rt_A");
  uint up1 = inum(".."), up2 = inum("../..");
  int mk = mkfile("here", "h"); // the working directory still works
  int cd = chdir("../../..");
  if (inum(".") != home)
    chdir("/"); // get back no matter what (tests run from /)
  CHECK(r == 0);
  CHECK(up1 == ia && up2 == ic);
  CHECK(mk == 0 && cd == 0);
  CHECK(readall("rt_C/rt_A/B/here", buf, sizeof(buf)) == 1);
  CHECK(nlink("rt_C") == 2 && inum("rt_C/rt_A/..") == ic);
  CHECK(unlink("rt_C/rt_A/B/here") == 0 && unlink("rt_C/rt_A/B") == 0);
  CHECK(unlink("rt_C/rt_A") == 0 && unlink("rt_C") == 0);
}

static void
edge_deleted_parent(void)
{
  // Nothing may be moved into a directory that has been unlinked (here,
  // our own working directory): the moved file would be lost.
  CHECK(mkfile("/rt_F", "f") == 0 && mkdir("/rt_D") == 0);
  CHECK(chdir("/rt_D") == 0);
  int u = unlink("/rt_D");
  int r1 = rename("/rt_F", "rt_G");
  int r2 = rename("/rt_F", "/rt_D/rt_G");
  chdir("/");
  CHECK(u == 0);
  CHECK(r1 == -1 && r2 == -1);
  CHECK(nlink("/rt_F") == 1);
  CHECK(unlink("/rt_F") == 0);
}

static void
edge_mv(void)
{
  // The mv program: files, directories, and its error exit status.
  char buf[16];
  CHECK(mkfile("rt_m1", "mv") == 0 && mkdir("rt_md") == 0);
  CHECK(runmv("rt_m1", "rt_md/rt_m2") == 0); // a file into a directory
  CHECK(!exists("rt_m1"));
  CHECK(readall("rt_md/rt_m2", buf, sizeof(buf)) == 2);
  CHECK(runmv("rt_md", "rt_md2") == 0); // a directory
  CHECK(!exists("rt_md") && readall("rt_md2/rt_m2", buf, sizeof(buf)) == 2);
  CHECK(runmv("rt_nosuch", "rt_x") == 1);       // old doesn't exist
  CHECK(runmv("rt_md2", "rt_md2/sub") == 1);    // into its own subtree
  CHECK(unlink("rt_md2/rt_m2") == 0 && unlink("rt_md2") == 0);
}

// ---------------------------------------------------------------- leaks
// Each loop runs more times than the disk has inodes (200). If a
// replaced inode were not freed, creating files would start to fail
// before the loop ends.

#define LEAKN 220

static void
leak_file(void)
{
  int before = nlink(".");
  for (int i = 0; i < LEAKN; i++) {
    CHECK(mkfile("rt_ls", "source") == 0);
    CHECK(rename("rt_ls", "rt_ld") == 0); // replaces rt_ld after round 1
  }
  CHECK(nlink(".") == before);
  CHECK(unlink("rt_ld") == 0);
}

static void
leak_openfile(void)
{
  // The replaced file is open; it must be freed when it is closed.
  char b[4];
  for (int i = 0; i < LEAKN; i++) {
    CHECK(mkfile("rt_lo", "old") == 0);
    int fd = open("rt_lo", O_RDONLY);
    CHECK(fd >= 0);
    CHECK(mkfile("rt_ls", "new") == 0);
    CHECK(rename("rt_ls", "rt_lo") == 0);
    CHECK(read(fd, b, 3) == 3 && b[0] == 'o'); // still the old data
    close(fd);
  }
  CHECK(unlink("rt_lo") == 0);
}

static void
leak_dir(void)
{
  // A directory replaces an empty directory, which must be freed, and
  // the parent's link count must not drift.
  int before = nlink(".");
  CHECK(mkdir("rt_lsd") == 0);
  for (int i = 0; i < LEAKN; i++) {
    CHECK(mkdir("rt_ltd") == 0);
    CHECK(rename("rt_lsd", "rt_ltd") == 0);
    CHECK(rename("rt_ltd", "rt_lsd") == 0);
  }
  CHECK(nlink(".") == before + 1);
  CHECK(unlink("rt_lsd") == 0);
  CHECK(nlink(".") == before);
}

// ---------------------------------------------------------------- races
// These must not deadlock (the test would hang), must not panic, and
// must leave the tree consistent.

#define NOPS 300

static void
race_tree(void)
{
  // 4 processes move directories M0-M3 and files F0-F3 among T0-T2,
  // nest directories inside each other and pull them back out, try
  // moves into a directory's own subtree, and create/unlink files.
  char a[64], b[64], *T[] = {"T0", "T1", "T2"};
  int ndirs = 0, nF = 0;
  CHECK(mkdir("rt_s") == 0);
  for (int i = 0; i < 3; i++)
    CHECK(mkdir(pj(a, "rt_s", T[i])) == 0);
  CHECK(mkdir("rt_s/T0/M0") == 0 && mkdir("rt_s/T0/M1") == 0);
  CHECK(mkdir("rt_s/T1/M2") == 0 && mkdir("rt_s/T2/M3") == 0);
  CHECK(mkfile("rt_s/T0/F0", "0") == 0 && mkfile("rt_s/T1/F1", "1") == 0);
  CHECK(mkfile("rt_s/T2/F2", "2") == 0 && mkfile("rt_s/T2/F3", "3") == 0);

  for (int c = 0; c < 4; c++) {
    if (fork() == 0) {
      rngstate = getpid() * 7919 + c;
      for (int n = 0; n < NOPS; n++) {
        int i = rnd(3), j = rnd(3), k = rnd(4), m = rnd(4);
        char Mk[3] = {'M', '0' + k, 0}, Mm[3] = {'M', '0' + m, 0};
        char Fk[3] = {'F', '0' + k, 0}, tmp[4] = {'t', '0' + c, 0, 0};
        char x[64], y[64];
        // Each path is built in its own statements: two pj() calls on a
        // shared buffer inside one rename(...) call could run in either
        // order.
        switch (rnd(7)) {
        case 0: // move a directory to another top directory
          pj(x, "rt_s", T[i]);
          pj(a, x, Mk);
          pj(x, "rt_s", T[j]);
          pj(b, x, Mk);
          rename(a, b);
          break;
        case 1: // nest Mk inside Mm: rt_s/Ti/Mk -> rt_s/Tj/Mm/Mk
          if (k == m)
            break;
          pj(x, "rt_s", T[i]);
          pj(a, x, Mk);
          pj(x, "rt_s", T[j]);
          pj(y, x, Mm);
          pj(b, y, Mk);
          rename(a, b);
          break;
        case 2: // pull Mk back out: rt_s/Tj/Mm/Mk -> rt_s/Ti/Mk
          if (k == m)
            break;
          pj(x, "rt_s", T[j]);
          pj(y, x, Mm);
          pj(a, y, Mk);
          pj(x, "rt_s", T[i]);
          pj(b, x, Mk);
          rename(a, b);
          break;
        case 3: // move a file between top directories
          pj(x, "rt_s", T[i]);
          pj(a, x, Fk);
          pj(x, "rt_s", T[j]);
          pj(b, x, Fk);
          rename(a, b);
          break;
        case 4: // move a file into Mm and back
          pj(x, "rt_s", T[i]);
          pj(a, x, Fk);
          pj(x, "rt_s", T[j]);
          pj(y, x, Mm);
          pj(b, y, Fk);
          if (rename(a, b) == 0)
            rename(b, a);
          break;
        case 5: // into its own subtree: rt_s/Ti/Mk -> rt_s/Ti/Mk/Mm/Mk
          if (k == m)
            break;
          pj(x, "rt_s", T[i]);
          pj(a, x, Mk);
          pj(y, a, Mm);
          pj(b, y, Mk);
          if (rename(a, b) == 0) { // must always fail
            printf("  race_tree: rename %s %s succeeded\n", a, b);
            exit(1);
          }
          break;
        case 6: // create and unlink a file inside a moving directory
          pj(x, "rt_s", T[i]);
          pj(y, x, Mk);
          pj(a, y, tmp);
          if (mkfile(a, "t") == 0)
            unlink(a);
          break;
        }
      }
      exit(0);
    }
  }
  CHECK(waitall(4));
  CHECK(checktree("rt_s", inum("."), 0, &ndirs, &nF) == 0);
  CHECK(ndirs == 1 + 3 + 4); // no directory lost or cut off
  CHECK(nF == 4);            // each file exactly once
  rmtree("rt_s", 0);
  CHECK(!exists("rt_s"));
}

static void
race_unlink(void)
{
  // rename racing unlink on the same names, for files and directories.
  int ndirs = 0, nF = 0;
  CHECK(mkdir("rt_u") == 0);
  if (fork() == 0) {
    for (int i = 0; i < NOPS; i++) {
      mkfile("rt_u/a", "a");
      rename("rt_u/a", "rt_u/b");
      mkdir("rt_u/da");
      rename("rt_u/da", "rt_u/db"); // may replace an empty db
    }
    exit(0);
  }
  if (fork() == 0) {
    for (int i = 0; i < NOPS; i++) {
      unlink("rt_u/a");
      unlink("rt_u/b");
      unlink("rt_u/db");
      unlink("rt_u/da");
    }
    exit(0);
  }
  CHECK(waitall(2));
  CHECK(checktree("rt_u", inum("."), 0, &ndirs, &nF) == 0);
  rmtree("rt_u", 0);
  CHECK(!exists("rt_u"));
}

static void
race_fill(void)
{
  // A directory replaces an empty target while another process keeps
  // creating a file inside that target. The file must never end up in
  // a freed directory, and the counts must stay right.
  int ndirs = 0, nF = 0;
  CHECK(mkdir("rt_v") == 0 && mkdir("rt_v/s") == 0);
  if (fork() == 0) {
    for (int i = 0; i < NOPS; i++) {
      mkdir("rt_v/t");
      if (rename("rt_v/s", "rt_v/t") == 0 && rename("rt_v/t", "rt_v/s") != 0)
        exit(1); // nothing else moves t, so moving it back must work
    }
    exit(0);
  }
  if (fork() == 0) {
    for (int i = 0; i < NOPS; i++) {
      if (mkfile("rt_v/t/f", "f") == 0)
        unlink("rt_v/t/f");
    }
    exit(0);
  }
  CHECK(waitall(2));
  CHECK(isdir("rt_v/s"));
  CHECK(checktree("rt_v", inum("."), 0, &ndirs, &nF) == 0);
  rmtree("rt_v", 0);
  CHECK(!exists("rt_v"));
}

static void
race_lookup(void)
{
  // One process moves a directory back and forth while others look up
  // paths through it, chdir into it, and create files next to it.
  char buf[8];
  int ndirs = 0, nF = 0;
  CHECK(mkdir("rt_w") == 0 && mkdir("rt_w/b") == 0 && mkdir("rt_w/a") == 0);
  CHECK(mkfile("rt_w/a/f", "f") == 0);
  if (fork() == 0) {
    for (int i = 0; i < NOPS; i++) {
      // only this process moves a, so both renames must succeed
      if (rename("rt_w/a", "rt_w/b/a") != 0 || rename("rt_w/b/a", "rt_w/a") != 0)
        exit(1);
    }
    exit(0);
  }
  if (fork() == 0) {
    for (int i = 0; i < NOPS; i++) {
      readall("rt_w/a/f", buf, sizeof(buf));
      readall("rt_w/b/a/f", buf, sizeof(buf));
      if (chdir("rt_w/a") == 0) {
        inum("f");
        inum("..");
        chdir("/");
      }
    }
    exit(0);
  }
  if (fork() == 0) {
    for (int i = 0; i < NOPS; i++) {
      inum("rt_w/b/a/f");
      if (mkfile("rt_w/b/tmp", "x") == 0)
        unlink("rt_w/b/tmp");
    }
    exit(0);
  }
  CHECK(waitall(3));
  CHECK(readall("rt_w/a/f", buf, sizeof(buf)) == 1);
  CHECK(checktree("rt_w", inum("."), 0, &ndirs, &nF) == 0);
  CHECK(ndirs == 3);
  rmtree("rt_w", 0);
  CHECK(!exists("rt_w"));
}

// ---------------------------------------------------------- crash test

static void
crashloop(void)
{
  // Run on a fresh file system; renamecrash.py kills QEMU at a random
  // moment, reboots, and runs crashcheck.
  if (mkdir("rc_1") < 0 || mkdir("rc_2") < 0 || mkdir("rc_3") < 0 ||
      mkdir("rc_4") < 0 || mkdir("rc_3/s") < 0 ||
      mkfile("rc_3/s/inner", "inner") < 0 || mkfile("rc_1/f", "payload") < 0 ||
      mkfile("rc_b", "v0") < 0) {
    printf("crashloop: setup failed (run it on a fresh fs.img)\n");
    exit(1);
  }
  printf("crashloop: running\n");
  for (int i = 0;; i++) {
    // a file moving between two directories
    if (rename("rc_1/f", "rc_2/f") != 0 || rename("rc_2/f", "rc_1/f") != 0) {
      printf("crashloop: FAIL file move\n");
      exit(1);
    }
    // a directory moving between two parents (updates .. and nlink)
    if (rename("rc_3/s", "rc_4/s") != 0 || rename("rc_4/s", "rc_3/s") != 0) {
      printf("crashloop: FAIL directory move\n");
      exit(1);
    }
    // a new file replacing rc_b (the old rc_b must be freed)
    if (mkfile("rc_a", "v1") != 0 || rename("rc_a", "rc_b") != 0) {
      printf("crashloop: FAIL replace\n");
      exit(1);
    }
    if (i % 25 == 0)
      printf("crashloop: %d\n", i);
  }
}

static void
crashcheck(void)
{
  char buf[16], p[32];
  int bad = 0, ndirs = 0, nF = 0;

  // The file is in exactly one of its two directories, intact.
  int f1 = exists("rc_1/f"), f2 = exists("rc_2/f");
  if (f1 + f2 != 1) {
    printf("crashcheck: FAIL file has %d names (want exactly 1)\n", f1 + f2);
    bad = 1;
  } else {
    char *path = f1 ? "rc_1/f" : "rc_2/f";
    if (nlink(path) != 1 || readall(path, buf, sizeof(buf)) != 7 ||
        strcmp(buf, "payload") != 0) {
      printf("crashcheck: FAIL %s is damaged\n", path);
      bad = 1;
    }
  }

  // The directory is under exactly one parent, and .. and nlink agree.
  int s3 = exists("rc_3/s"), s4 = exists("rc_4/s");
  if (s3 + s4 != 1) {
    printf("crashcheck: FAIL directory has %d names (want exactly 1)\n",
           s3 + s4);
    bad = 1;
  } else {
    char *par = s3 ? "rc_3" : "rc_4", *other = s3 ? "rc_4" : "rc_3";
    pj(p, par, "s/..");
    if (inum(p) != inum(par)) {
      printf("crashcheck: FAIL %s/s/.. is wrong\n", par);
      bad = 1;
    }
    if (nlink(par) != 2 || nlink(other) != 1) {
      printf("crashcheck: FAIL parent link counts %d/%d (want 2/1)\n",
             nlink(par), nlink(other));
      bad = 1;
    }
    pj(p, par, "s/inner");
    if (readall(p, buf, sizeof(buf)) != 5) {
      printf("crashcheck: FAIL %s is missing\n", p);
      bad = 1;
    }
  }

  // rc_b holds the old or the new version, never neither; rc_a, if a
  // crash came between creating it and renaming it, is a lone file.
  int nb = readall("rc_b", buf, sizeof(buf));
  if (nb != 2 || nlink("rc_b") != 1 ||
      (strcmp(buf, "v0") != 0 && strcmp(buf, "v1") != 0)) {
    printf("crashcheck: FAIL rc_b is missing or damaged\n");
    bad = 1;
  }
  if (exists("rc_a") && nlink("rc_a") != 1) {
    printf("crashcheck: FAIL rc_a has nlink %d\n", nlink("rc_a"));
    bad = 1;
  }

  // The whole tree is consistent, and rename still works.
  if (checktree(".", inum("."), 0, &ndirs, &nF) < 0) {
    printf("crashcheck: FAIL tree check\n");
    bad = 1;
  }
  if (mkfile("rc_post", "p") != 0 || rename("rc_post", "rc_post2") != 0 ||
      unlink("rc_post2") != 0) {
    printf("crashcheck: FAIL rename after recovery\n");
    bad = 1;
  }
  if (bad)
    printf("crashcheck: FAIL\n");
  else
    printf("crashcheck: OK\n");
  exit(bad);
}

// ---------------------------------------------------------------- main

struct test {
  void (*f)(void);
  char *name;
} tests[] = {
  {edge_badnames, "edge_badnames"},
  {edge_crossdir_replace, "edge_crossdir_replace"},
  {edge_crossdir_dirreplace, "edge_crossdir_dirreplace"},
  {edge_longname, "edge_longname"},
  {edge_openfd, "edge_openfd"},
  {edge_cwd_moved, "edge_cwd_moved"},
  {edge_deleted_parent, "edge_deleted_parent"},
  {edge_mv, "edge_mv"},
  {leak_file, "leak_file"},
  {leak_openfile, "leak_openfile"},
  {leak_dir, "leak_dir"},
  {race_tree, "race_tree"},
  {race_unlink, "race_unlink"},
  {race_fill, "race_fill"},
  {race_lookup, "race_lookup"},
  {0, 0},
};

int
main(int argc, char *argv[])
{
  char *prefix = argc > 1 ? argv[1] : "";
  int ran = 0;

  if (strcmp(prefix, "crashloop") == 0)
    crashloop();
  if (strcmp(prefix, "crashcheck") == 0)
    crashcheck();

  for (struct test *t = tests; t->name; t++) {
    if (!hasprefix(t->name, prefix))
      continue;
    int before = failures;
    curtest = t->name;
    printf("test %s: ", t->name);
    t->f();
    if (failures == before)
      printf("OK\n");
    ran++;
  }
  if (ran == 0)
    printf("renametest: no test matches %s\n", prefix);
  else if (failures == 0)
    printf("renametest: ALL %d TESTS PASSED\n", ran);
  else
    printf("renametest: %d FAILURE(S)\n", failures);
  exit(failures != 0);
}
