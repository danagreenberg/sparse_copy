#define _POSIX_C_SOURCE 200809L

#include <unistd.h>    // read, write, lseek, close, ftruncate, STDERR_FILENO
#include <fcntl.h>     // open והדגלים O_RDONLY, O_CREAT...
#include <sys/stat.h>  // fstat, fchmod, S_ISREG
#include <errno.h>     // המשתנה errno והקודים כמו EINTR
#include <string.h>    // strlen, strerror
#include <stdlib.h>    // strtol

#define DEFAULT_BUF 4096
#define MIN_BUF 64
#define MAX_BUF 1048576

static int write_all(int fd, const char *buf, size_t len) {
    while (len > 0) {                      // כל עוד נשאר מה לכתוב
        ssize_t n = write(fd, buf, len);   // מנסים לכתוב את כל מה שנשאר
        if (n < 0) {                       // נכשל?
            if (errno == EINTR) continue;  // רק נקטע ע"י סיגנל, מנסים שוב
            return -1;                     // שגיאה אמיתית
        }
        buf += n;                          // מקדמים את המצביע אחרי מה שנכתב
        len -= (size_t)n;                  // ומקטינים את מה שנשאר
    }
    return 0;                              // הכול נכתב
}

static void put_str(int fd, const char *s) {
    write_all(fd, s, strlen(s));
}

/* מדפיסה: Error: <מה קרה> '<קובץ>': <הסיבה מ-errno> */
static void print_err(const char *what, const char *path) {
    int saved = errno;              /* שומרים את errno מיד */
    put_str(STDERR_FILENO, "Error: ");
    put_str(STDERR_FILENO, what);
    put_str(STDERR_FILENO, " '");
    put_str(STDERR_FILENO, path);
    put_str(STDERR_FILENO, "': ");
    put_str(STDERR_FILENO, strerror(saved));
    put_str(STDERR_FILENO, "\n");
}

/* קוראת שורה אחת מהמקלדת לתוך line (בלי ה-'\n').
 * מחזירה 1 אם נקראה שורה, 0 ב-EOF, 1- בשגיאה */
static int read_line(char *line, size_t size) {
    size_t len = 0;
    char c;
    for (;;) {
        ssize_t n = read(STDIN_FILENO, &c, 1);  /* תו אחד בכל פעם */
        if (n == -1) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) {                  /* EOF (Ctrl+D) */
            if (len == 0) return 0;
            break;                     /* שורה אחרונה בלי Enter */
        }
        if (c == '\n') break;          /* המשתמש לחץ Enter */
        if (len < size - 1) line[len++] = c;  /* שורה ארוכה מדי: מתעלמים מהשאר */
    }
    line[len] = '\0';
    return 1;
}

/* שואלת אם לדרוס. מחזירה 1 = כן, 0 = לא/EOF, 1- = שגיאה */
static int ask_overwrite(const char *dst_path) {
    char line[64];
    for (;;) {
        put_str(STDOUT_FILENO, "Destination file '");
        put_str(STDOUT_FILENO, dst_path);
        put_str(STDOUT_FILENO, "' already exists. Copying will overwrite its contents.\n");
        put_str(STDOUT_FILENO, "Do you want to continue? (y/n): ");
        int r = read_line(line, sizeof line);
        if (r == -1) return -1;
        if (r == 0) return 0;                 /* EOF = לא מאשרים */
        if (strcmp(line, "y") == 0 || strcmp(line, "Y") == 0) return 1;
        if (strcmp(line, "n") == 0 || strcmp(line, "N") == 0) return 0;
        /* כל דבר אחר (כולל שורה ריקה): שואלים שוב */
    }
}

/* "בית דליל": התו '0' (0x30) או בית NULL (0x00) */
static int is_sparse(char c) {
    return c == '0' || c == '\0';
}

/* מדפיסה שגיאה, סוגרת את שני הקבצים, ומחזירה 1 (קוד יציאה) */
static int fail(const char *what, const char *path, int fd1, int fd2) {
    print_err(what, path);
    close(fd1);
    close(fd2);
    return 1;
}

int main(int argc, char *argv[]) {
    if (argc != 3 && argc != 4) {
        put_str(STDERR_FILENO,
            "Usage: ./sparse_copy <source_file> <destination_file> [buffer_size]\n");
        return 1;
    }
    long buf_size = DEFAULT_BUF;        // אם לא נשלח, 4096
    if (argc == 4) {
        char *end;
        errno = 0;                      // מאפסים כדי לזהות גלישה
        buf_size = strtol(argv[3], &end, 10);
        if (errno != 0                  // המספר ענק מדי (ERANGE)
            || end == argv[3]           // לא היה מספר בכלל ("abc")
            || *end != '\0'             // זבל אחרי המספר ("12x")
            || buf_size < MIN_BUF || buf_size > MAX_BUF) {   // מחוץ לטווח
            put_str(STDERR_FILENO, "Error: buffer_size must be an integer between 64 and 1048576\n");
            return 1;
        }
    }
    const char *src_path = argv[1];

    /* פתיחה לקריאה בלבד: לא נשנה את המקור אף פעם */
    int src_fd = open(src_path, O_RDONLY);
    if (src_fd == -1) {
        print_err("cannot open source", src_path);
        return 1;
    }

    /* fstat ממלא את src_st במידע מה-inode: סוג, הרשאות, גודל */
    struct stat src_st;
    if (fstat(src_fd, &src_st) == -1) {
        print_err("cannot stat source", src_path);
        close(src_fd);
        return 1;
    }

    /* מוודאים שזה קובץ רגיל ולא תיקייה או התקן */
    if (!S_ISREG(src_st.st_mode)) {
        put_str(STDERR_FILENO, "Error: source '");
        put_str(STDERR_FILENO, src_path);
        put_str(STDERR_FILENO, "' is not a regular file\n");
        close(src_fd);
        return 1;
    }

    const char *dst_path = argv[2];
    struct stat dst_st;

    if (stat(dst_path, &dst_st) == 0) {          /* היעד קיים */
        /* בדיקת דריסה עצמית: אותו התקן + אותו inode = אותו קובץ */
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
            return 0;                                 /* לפי התרגיל: יציאה עם 0 */
        }
    } else if (errno != ENOENT) {                     /* stat נכשל לא בגלל "לא קיים" */
        print_err("cannot stat destination", dst_path);
        close(src_fd);
        return 1;
    }

    /* פתיחה לכתיבה: יוצרים אם לא קיים, מרוקנים אם קיים */
    int dst_fd = open(dst_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (dst_fd == -1) {
        print_err("cannot open destination", dst_path);
        close(src_fd);
        return 1;
    }

    static char buf[MAX_BUF];      /* החוצץ: 1MB, משתמשים רק ב-buf_size הראשונים */
    off_t total_bytes_read = 0;    /* כמה בתים נקראו בסך הכול, לשלב 5 */

    for (;;) {
        /* 1. קריאת חוצץ */
        ssize_t n = read(src_fd, buf, (size_t)buf_size);
        if (n == -1) {
            if (errno == EINTR) continue;          /* נקטע, מנסים שוב */
            return fail("cannot read source", src_path, src_fd, dst_fd);
        }
        if (n == 0) break;                         /* EOF, סיימנו */
        total_bytes_read += n;

        /* 2. סריקת רצפים בתוך מה שנקרא */
        ssize_t i = 0;
        while (i < n) {
            ssize_t start = i;                     /* תחילת הרצף הנוכחי */
            if (is_sparse(buf[i])) {
                /* Zero Run: מתקדמים עד סוף רצף האפסים */
                while (i < n && is_sparse(buf[i])) i++;
                /* לא כותבים! רק מזיזים את המיקום ביעד קדימה = חור */
                if (lseek(dst_fd, (off_t)(i - start), SEEK_CUR) == -1)
                    return fail("cannot seek in destination", dst_path, src_fd, dst_fd);
            } else {
                /* Data Run: מתקדמים עד סוף רצף הנתונים */
                while (i < n && !is_sparse(buf[i])) i++;
                /* כותבים את כל הרצף בבת אחת */
                if (write_all(dst_fd, buf + start, (size_t)(i - start)) == -1)
                    return fail("cannot write destination", dst_path, src_fd, dst_fd);
            }
        }
    }

    /* 3. קיבוע הגודל הסופי: אם הקובץ נגמר בחור, lseek לבד לא עדכן את st_size */
    if (ftruncate(dst_fd, total_bytes_read) == -1)
        return fail("cannot set size of destination", dst_path, src_fd, dst_fd);

    /* שימור הרשאות: אותן הרשאות rwx כמו למקור */
    if (fchmod(dst_fd, src_st.st_mode & 0777) == -1)
        return fail("cannot set permissions of destination", dst_path, src_fd, dst_fd);

    /* סגירה, גם היא קריאת מערכת שחייבים לבדוק */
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
