/*
 * sparse_copy.c - Copy a file and turn runs of zero bytes into holes.
 *
 * Course:  System Programming (Linux), Shenkar - Programming Exercise 1
 * Usage:   ./sparse_copy <source_file> <destination_file> [buffer_size]
 *
 * The program talks to the Linux kernel ONLY through system calls
 * (open, read, write, lseek, ftruncate, fstat/stat, fchmod, close).
 * stdio.h is not used at all: every message is printed with write().
 *
 * A "sparse byte" is the text character '0' (0x30) or a NULL byte (0x00).
 * Runs of sparse bytes are not written to the destination; instead the
 * file offset is moved forward with lseek(), which leaves a hole that
 * takes no disk blocks and reads back as 0x00.
 */

/* -std=c17 hides POSIX functions such as ftruncate() and fchmod();
 * this macro (defined before any #include) makes them visible again. */
#define _POSIX_C_SOURCE 200809L

#include <unistd.h>     /* read, write, lseek, close, ftruncate, STD*_FILENO */
#include <fcntl.h>      /* open and the O_* flags */
#include <sys/stat.h>   /* struct stat, fstat, stat, fchmod, S_ISREG */
#include <errno.h>      /* errno, EINTR, ENOENT */
#include <string.h>     /* strlen, strerror, strcmp */
#include <stdlib.h>     /* strtol */

#define DEFAULT_BUF 4096       /* default buffer: one EXT4 block / one memory page */
#define MIN_BUF     64         /* smallest buffer_size allowed */
#define MAX_BUF     1048576    /* largest buffer_size allowed (1 MiB) */

/* ------------------------------------------------------------------ */
/* Output helpers (replacements for printf, built on write())          */
/* ------------------------------------------------------------------ */

/*
 * write_all - write exactly len bytes from buf to fd.
 * write() may write fewer bytes than requested (partial write) or be
 * interrupted by a signal before writing anything (returns -1, errno EINTR).
 * We loop until every byte is written.
 * Returns 0 on success, -1 on a real error (errno is set by write).
 */
static int write_all(int fd, const char *buf, size_t len) {
    while (len > 0) {
        ssize_t n = write(fd, buf, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;           /* interrupted: just try again */
            return -1;              /* real error */
        }
        buf += n;                   /* skip the bytes already written */
        len -= (size_t)n;
    }
    return 0;
}

/* put_str - print a NUL-terminated string to fd (STDOUT_FILENO / STDERR_FILENO). */
static void put_str(int fd, const char *s) {
    write_all(fd, s, strlen(s));
}

/*
 * print_err - print "Error: <what> '<path>': <reason>" to stderr.
 * errno is saved first, because the write() calls below may change it.
 */
static void print_err(const char *what, const char *path) {
    int saved = errno;
    put_str(STDERR_FILENO, "Error: ");
    put_str(STDERR_FILENO, what);
    put_str(STDERR_FILENO, " '");
    put_str(STDERR_FILENO, path);
    put_str(STDERR_FILENO, "': ");
    put_str(STDERR_FILENO, strerror(saved));
    put_str(STDERR_FILENO, "\n");
}

/* ------------------------------------------------------------------ */
/* Overwrite prompt                                                    */
/* ------------------------------------------------------------------ */

/*
 * read_line - read one line from stdin with read(), without the '\n'.
 * Reads one character per call: this is only for a short answer typed by
 * the user, and it guarantees we stop exactly at Enter. A line longer than
 * the buffer is cut (the rest is read and dropped), so no overflow.
 * Returns 1 if a line was read, 0 on EOF (Ctrl+D), -1 on error.
 */
static int read_line(char *line, size_t size) {
    size_t len = 0;
    char c;
    for (;;) {
        ssize_t n = read(STDIN_FILENO, &c, 1);
        if (n == -1) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0) {               /* EOF */
            if (len == 0)
                return 0;
            break;                  /* last line had no '\n' */
        }
        if (c == '\n')
            break;
        if (len < size - 1)         /* keep room for the final '\0' */
            line[len++] = c;
    }
    line[len] = '\0';
    return 1;
}

/*
 * ask_overwrite - ask whether an existing destination may be overwritten.
 * The question is repeated until the answer is exactly y/Y or n/N.
 * Returns 1 = yes, 0 = no (or EOF), -1 = read error.
 */
static int ask_overwrite(const char *dst_path) {
    char line[64];
    for (;;) {
        put_str(STDOUT_FILENO, "Destination file '");
        put_str(STDOUT_FILENO, dst_path);
        put_str(STDOUT_FILENO, "' already exists. Copying will overwrite its contents.\n");
        put_str(STDOUT_FILENO, "Do you want to continue? (y/n): ");

        int r = read_line(line, sizeof line);
        if (r == -1)
            return -1;
        if (r == 0)
            return 0;               /* EOF: treat as "no" */
        if (strcmp(line, "y") == 0 || strcmp(line, "Y") == 0)
            return 1;
        if (strcmp(line, "n") == 0 || strcmp(line, "N") == 0)
            return 0;
        /* anything else (wrong text, empty line): ask again */
    }
}

/* ------------------------------------------------------------------ */
/* Sparse copy helpers                                                 */
/* ------------------------------------------------------------------ */

/* is_sparse - 1 if c is a sparse byte ('0' = 0x30 or NULL = 0x00), else 0. */
static int is_sparse(char c) {
    return c == '0' || c == '\0';
}

/*
 * fail - error path once both files are open:
 * print the error (before close() can change errno), close both
 * descriptors, and return exit code 1.
 */
static int fail(const char *what, const char *path, int fd1, int fd2) {
    print_err(what, path);
    close(fd1);
    close(fd2);
    return 1;
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

int main(int argc, char *argv[]) {
    /* ---- 1. Validate the command-line arguments ---- */

    /* argc counts the program name too: 2 or 3 arguments => argc 3 or 4 */
    if (argc != 3 && argc != 4) {
        put_str(STDERR_FILENO,
                "Usage: ./sparse_copy <source_file> <destination_file> [buffer_size]\n");
        return 1;
    }

    long buf_size = DEFAULT_BUF;
    if (argc == 4) {
        /* strtol (not atoi) lets us detect bad input:
         *   end == argv[3]  -> no digits at all ("abc")
         *   *end != '\0'    -> junk after the number ("12x")
         *   errno != 0      -> number too large (ERANGE)          */
        char *end;
        errno = 0;
        buf_size = strtol(argv[3], &end, 10);
        if (errno != 0 || end == argv[3] || *end != '\0'
            || buf_size < MIN_BUF || buf_size > MAX_BUF) {
            put_str(STDERR_FILENO,
                    "Error: buffer_size must be an integer between 64 and 1048576\n");
            return 1;
        }
    }

    const char *src_path = argv[1];
    const char *dst_path = argv[2];

    /* ---- 2. Open and check the source file ---- */

    /* O_RDONLY: read only - the source is never modified.
     * Fails with -1 if the file does not exist or is not readable. */
    int src_fd = open(src_path, O_RDONLY);
    if (src_fd == -1) {
        print_err("cannot open source", src_path);
        return 1;
    }

    /* fstat fills src_st from the inode of the file we just opened:
     * st_mode (type + permissions), st_dev/st_ino (identity), st_size. */
    struct stat src_st;
    if (fstat(src_fd, &src_st) == -1) {
        print_err("cannot stat source", src_path);
        close(src_fd);
        return 1;
    }

    /* open() succeeds on a directory too, so check for a regular file */
    if (!S_ISREG(src_st.st_mode)) {
        put_str(STDERR_FILENO, "Error: source '");
        put_str(STDERR_FILENO, src_path);
        put_str(STDERR_FILENO, "' is not a regular file\n");
        close(src_fd);
        return 1;
    }

    /* ---- 3. Destination: self-overwrite check and y/n prompt ---- */

    /* stat (by name) because the destination is not open yet.
     * 0 = exists; -1 with ENOENT = does not exist (fine, it will be created). */
    struct stat dst_st;
    if (stat(dst_path, &dst_st) == 0) {
        /* Same device + same inode = same file (even through another name
         * or a link). O_TRUNC would then erase the source before we read it. */
        if (dst_st.st_dev == src_st.st_dev && dst_st.st_ino == src_st.st_ino) {
            put_str(STDERR_FILENO, "Error: source and destination are the same file\n");
            close(src_fd);
            return 1;
        }
        int ans = ask_overwrite(dst_path);
        if (ans == -1) {
            print_err("cannot read answer from", "stdin");
            close(src_fd);
            return 1;
        }
        if (ans == 0) {
            put_str(STDOUT_FILENO, "Copy operation aborted by user.\n");
            close(src_fd);
            return 0;               /* user said no: exit 0, destination untouched */
        }
    } else if (errno != ENOENT) {
        print_err("cannot stat destination", dst_path);
        close(src_fd);
        return 1;
    }

    /* O_WRONLY: write only.  O_CREAT: create if missing (needs a mode).
     * O_TRUNC: empty an existing file.  0644 is temporary - the source's
     * permissions are applied with fchmod() at the end (umask-independent). */
    int dst_fd = open(dst_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (dst_fd == -1) {
        print_err("cannot open destination", dst_path);
        close(src_fd);
        return 1;
    }

    /* ---- 4. Sparse copy loop ---- */

    /* static: a 1 MiB array would be too big for the stack.
     * Each read() uses only the first buf_size bytes. */
    static char buf[MAX_BUF];
    off_t total_bytes_read = 0;     /* final logical size, for ftruncate */

    for (;;) {
        /* Step 1 - Buffer Read: up to buf_size bytes, one system call */
        ssize_t n = read(src_fd, buf, (size_t)buf_size);
        if (n == -1) {
            if (errno == EINTR)
                continue;           /* interrupted: read again */
            return fail("cannot read source", src_path, src_fd, dst_fd);
        }
        if (n == 0)
            break;                  /* EOF */
        total_bytes_read += n;

        /* Step 2 - Run-Length Scanning: split the buffer into runs.
         * [start, i) is always one whole run of the same kind, so each run
         * costs exactly ONE system call - never one call per byte. */
        ssize_t i = 0;
        while (i < n) {
            ssize_t start = i;
            if (is_sparse(buf[i])) {
                /* Zero Run: find its end, then skip it in the destination.
                 * lseek(SEEK_CUR) only moves the file offset (no disk I/O);
                 * the gap becomes a hole once data is written after it. */
                while (i < n && is_sparse(buf[i]))
                    i++;
                if (lseek(dst_fd, (off_t)(i - start), SEEK_CUR) == -1)
                    return fail("cannot seek in destination", dst_path, src_fd, dst_fd);
            } else {
                /* Data Run: find its end, then write it with one full write */
                while (i < n && !is_sparse(buf[i]))
                    i++;
                if (write_all(dst_fd, buf + start, (size_t)(i - start)) == -1)
                    return fail("cannot write destination", dst_path, src_fd, dst_fd);
            }
        }
    }

    /* ---- 5. Trailing hole, permissions, cleanup ---- */

    /* If the source ends with zeros, the last action was lseek() with no
     * write() after it, so st_size was not updated. ftruncate sets the exact
     * logical size; any added tail is a hole as well. */
    if (ftruncate(dst_fd, total_bytes_read) == -1)
        return fail("cannot set size of destination", dst_path, src_fd, dst_fd);

    /* st_mode holds the file type AND the permissions; & 0777 keeps only
     * the rwx bits (owner, group, others) to copy to the destination. */
    if (fchmod(dst_fd, src_st.st_mode & 0777) == -1)
        return fail("cannot set permissions of destination", dst_path, src_fd, dst_fd);

    /* close() is a system call too: delayed write errors can show up here */
    if (close(dst_fd) == -1) {
        print_err("cannot close destination", dst_path);
        close(src_fd);
        return 1;
    }
    if (close(src_fd) == -1) {
        print_err("cannot close source", src_path);
        return 1;
    }
    return 0;
}
