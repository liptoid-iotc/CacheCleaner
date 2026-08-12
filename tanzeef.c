/*
 * tanzeef - Linux Cache & Logs Cleaner
 * أداة بسيطة لتنظيف الملفات المؤقتة، كاش الحزم، كاش المستخدم، والسجلات القديمة
 *
 * Compile: gcc -O2 -Wall -o tanzeef tanzeef.c
 * Usage:   ./tanzeef            (interactive menu)
 *          ./tanzeef --all      (clean everything)
 *          ./tanzeef --tmp --dry-run
 *          ./tanzeef --help
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <errno.h>
#include <pwd.h>
#include <ftw.h>

/* ---------- ألوان الطرفية ---------- */
#define C_RESET   "\033[0m"
#define C_BOLD    "\033[1m"
#define C_GREEN   "\033[32m"
#define C_YELLOW  "\033[33m"
#define C_RED     "\033[31m"
#define C_CYAN    "\033[36m"
#define C_GRAY    "\033[90m"

/* ---------- إعدادات عامة ---------- */
typedef struct {
    int dry_run;
    int assume_yes;
    int age_days;      /* عمر الملفات بالأيام قبل حذفها من tmp/logs */
    int do_tmp;
    int do_pkgcache;
    int do_usercache;
    int do_logs;
    int do_journal;
} options_t;

static options_t g_opt;
static unsigned long long g_total_freed = 0;   /* بايت */
static unsigned long long g_scan_size   = 0;   /* حجم الجولة الحالية قبل الحذف */
static unsigned long g_files_removed    = 0;

/* ---------- أدوات مساعدة ---------- */

static void human_size(unsigned long long bytes, char *out, size_t outlen) {
    const char *units[] = {"B", "KB", "MB", "GB", "TB"};
    double size = (double)bytes;
    int u = 0;
    while (size >= 1024.0 && u < 4) { size /= 1024.0; u++; }
    snprintf(out, outlen, "%.2f %s", size, units[u]);
}

static int is_root(void) {
    return geteuid() == 0;
}

static void print_header(const char *title) {
    printf("\n" C_BOLD C_CYAN "== %s ==" C_RESET "\n", title);
}

static int confirm(const char *msg) {
    if (g_opt.assume_yes) return 1;
    char buf[16];
    printf(C_YELLOW "%s [y/N]: " C_RESET, msg);
    fflush(stdout);
    if (!fgets(buf, sizeof(buf), stdin)) return 0;
    return (buf[0] == 'y' || buf[0] == 'Y');
}

/* أيام منذ آخر تعديل للملف */
static double file_age_days(time_t mtime) {
    time_t now = time(NULL);
    return difftime(now, mtime) / 86400.0;
}

/* ---------- المسح الحجمي (nftw) ---------- */
static int cb_size_only(const char *fpath, const struct stat *sb, int typeflag, struct FTW *ftwbuf) {
    (void)ftwbuf; (void)fpath;
    if (typeflag == FTW_F) g_scan_size += (unsigned long long)sb->st_size;
    return 0;
}

static unsigned long long dir_size(const char *path) {
    g_scan_size = 0;
    if (nftw(path, cb_size_only, 16, FTW_PHYS) != 0) return 0;
    return g_scan_size;
}

/* ---------- حذف الملفات القديمة داخل مجلد (غير عودي بعمق غير محدود لكن آمن) ---------- */
typedef struct {
    int min_age_days;
    int dry_run;
} clean_ctx_t;

static clean_ctx_t g_ctx;

static int cb_clean(const char *fpath, const struct stat *sb, int typeflag, struct FTW *ftwbuf) {
    (void)ftwbuf;
    if (typeflag != FTW_F) return 0;
    if (file_age_days(sb->st_mtime) < g_ctx.min_age_days) return 0;

    if (g_ctx.dry_run) {
        g_total_freed += (unsigned long long)sb->st_size;
        g_files_removed++;
        return 0;
    }
    if (remove(fpath) == 0) {
        g_total_freed += (unsigned long long)sb->st_size;
        g_files_removed++;
    }
    return 0;
}

static void clean_dir_by_age(const char *path, int min_age_days) {
    struct stat st;
    if (stat(path, &st) != 0) return; /* المجلد غير موجود، تجاهل */
    g_ctx.min_age_days = min_age_days;
    g_ctx.dry_run = g_opt.dry_run;
    nftw(path, cb_clean, 16, FTW_PHYS);
}

/* ---------- 1) الملفات المؤقتة /tmp و /var/tmp ---------- */
static void clean_tmp(void) {
    print_header("الملفات المؤقتة (/tmp, /var/tmp)");
    unsigned long long before = dir_size("/tmp") + dir_size("/var/tmp");
    char hbuf[32];
    human_size(before, hbuf, sizeof(hbuf));
    printf(C_GRAY "الحجم الحالي: %s (ملفات أقدم من %d يوم سيتم حذفها)\n" C_RESET, hbuf, g_opt.age_days);

    if (!g_opt.dry_run && !confirm("متابعة حذف الملفات المؤقتة القديمة؟")) {
        printf(C_YELLOW "تم التخطي.\n" C_RESET);
        return;
    }

    unsigned long long freed_before = g_total_freed;
    unsigned long files_before = g_files_removed;
    clean_dir_by_age("/tmp", g_opt.age_days);
    clean_dir_by_age("/var/tmp", g_opt.age_days);

    human_size(g_total_freed - freed_before, hbuf, sizeof(hbuf));
    printf(C_GREEN "%s تنظيف: %lu ملف، %s\n" C_RESET,
           g_opt.dry_run ? "[محاكاة]" : "تم", g_files_removed - files_before, hbuf);
}

/* ---------- 2) كاش مدير الحزم ---------- */
static void clean_pkgcache(void) {
    print_header("كاش مدير الحزم (Package Manager Cache)");

    unsigned long long before = 0;
    const char *cache_path = NULL;
    const char *clean_cmd  = NULL;
    const char *dryrun_note = NULL;

    if (access("/var/cache/apt/archives", F_OK) == 0) {
        cache_path = "/var/cache/apt/archives";
        clean_cmd  = "apt-get clean";
        dryrun_note = "apt-get clean";
    } else if (access("/var/cache/dnf", F_OK) == 0) {
        cache_path = "/var/cache/dnf";
        clean_cmd  = "dnf clean packages";
        dryrun_note = "dnf clean packages";
    } else if (access("/var/cache/pacman/pkg", F_OK) == 0) {
        cache_path = "/var/cache/pacman/pkg";
        clean_cmd  = "pacman -Sc --noconfirm";
        dryrun_note = "pacman -Sc";
    } else {
        printf(C_YELLOW "لم يتم التعرف على مدير حزم مدعوم (apt/dnf/pacman).\n" C_RESET);
        return;
    }

    before = dir_size(cache_path);
    char hbuf[32];
    human_size(before, hbuf, sizeof(hbuf));
    printf(C_GRAY "الحجم الحالي: %s  (%s)\n" C_RESET, hbuf, cache_path);

    if (!is_root()) {
        printf(C_RED "تحتاج صلاحيات root لتنظيف كاش الحزم (شغّل الأداة بـ sudo).\n" C_RESET);
        return;
    }

    if (g_opt.dry_run) {
        printf(C_CYAN "[محاكاة] كان سيتم تنفيذ: %s\n" C_RESET, dryrun_note);
        g_total_freed += before;
        return;
    }

    if (!confirm("متابعة تنظيف كاش الحزم؟")) {
        printf(C_YELLOW "تم التخطي.\n" C_RESET);
        return;
    }

    int rc = system(clean_cmd);
    unsigned long long after = dir_size(cache_path);
    unsigned long long freed = (before > after) ? (before - after) : 0;
    g_total_freed += freed;
    human_size(freed, hbuf, sizeof(hbuf));
    if (rc == 0)
        printf(C_GREEN "تم: تحرر %s\n" C_RESET, hbuf);
    else
        printf(C_RED "الأمر فشل أو انتهى برمز غير صفري.\n" C_RESET);
}

/* ---------- 3) كاش المستخدم ~/.cache ---------- */
static void clean_usercache(void) {
    print_header("كاش المستخدم (~/.cache)");

    const char *home = getenv("HOME");
    if (!home) {
        struct passwd *pw = getpwuid(getuid());
        home = pw ? pw->pw_dir : NULL;
    }
    if (!home) {
        printf(C_RED "تعذر تحديد مجلد المستخدم HOME.\n" C_RESET);
        return;
    }

    char path[1024];
    snprintf(path, sizeof(path), "%s/.cache", home);

    struct stat st;
    if (stat(path, &st) != 0) {
        printf(C_YELLOW "لا يوجد مجلد %s\n" C_RESET, path);
        return;
    }

    unsigned long long before = dir_size(path);
    char hbuf[32];
    human_size(before, hbuf, sizeof(hbuf));
    printf(C_GRAY "الحجم الحالي: %s\n" C_RESET, hbuf);

    if (!confirm("متابعة حذف كل محتويات كاش المستخدم؟ (سيُعاد بناؤه تلقائياً عند الحاجة)")) {
        printf(C_YELLOW "تم التخطي.\n" C_RESET);
        return;
    }

    unsigned long long freed_before = g_total_freed;
    unsigned long files_before = g_files_removed;
    clean_dir_by_age(path, 0); /* 0 يوم = كل الملفات */

    human_size(g_total_freed - freed_before, hbuf, sizeof(hbuf));
    printf(C_GREEN "%s تنظيف: %lu ملف، %s\n" C_RESET,
           g_opt.dry_run ? "[محاكاة]" : "تم", g_files_removed - files_before, hbuf);
}

/* ---------- 4) السجلات القديمة /var/log ---------- */
static int is_old_log_name(const char *name) {
    /* يستهدف فقط السجلات المدوَّرة/المضغوطة: .gz, .1, .2 ... وليس السجل النشط */
    size_t len = strlen(name);
    if (len > 3 && strcmp(name + len - 3, ".gz") == 0) return 1;
    /* اسم ينتهي برقم بعد نقطة مثل messages.1 */
    const char *dot = strrchr(name, '.');
    if (dot && dot != name) {
        int all_digits = 1;
        for (const char *p = dot + 1; *p; p++) {
            if (*p < '0' || *p > '9') { all_digits = 0; break; }
        }
        if (all_digits && strlen(dot + 1) > 0) return 1;
    }
    return 0;
}

static int cb_clean_logs(const char *fpath, const struct stat *sb, int typeflag, struct FTW *ftwbuf) {
    (void)ftwbuf;
    if (typeflag != FTW_F) return 0;
    const char *base = strrchr(fpath, '/');
    base = base ? base + 1 : fpath;
    if (!is_old_log_name(base)) return 0;
    if (file_age_days(sb->st_mtime) < g_opt.age_days) return 0;

    if (g_opt.dry_run) {
        g_total_freed += (unsigned long long)sb->st_size;
        g_files_removed++;
        return 0;
    }
    if (remove(fpath) == 0) {
        g_total_freed += (unsigned long long)sb->st_size;
        g_files_removed++;
    }
    return 0;
}

static void clean_logs(void) {
    print_header("السجلات القديمة (/var/log) - المدوَّرة والمضغوطة فقط");

    if (!is_root()) {
        printf(C_RED "تحتاج صلاحيات root للوصول لبعض السجلات (شغّل الأداة بـ sudo).\n" C_RESET);
        return;
    }

    if (!confirm("متابعة حذف ملفات السجلات القديمة (.gz و .N فقط، السجل النشط لن يُمس)؟")) {
        printf(C_YELLOW "تم التخطي.\n" C_RESET);
        return;
    }

    unsigned long long freed_before = g_total_freed;
    unsigned long files_before = g_files_removed;
    nftw("/var/log", cb_clean_logs, 16, FTW_PHYS);

    char hbuf[32];
    human_size(g_total_freed - freed_before, hbuf, sizeof(hbuf));
    printf(C_GREEN "%s تنظيف: %lu ملف، %s\n" C_RESET,
           g_opt.dry_run ? "[محاكاة]" : "تم", g_files_removed - files_before, hbuf);
}

/* ---------- 5) journalctl vacuum ---------- */
static void clean_journal(void) {
    print_header("سجلات systemd journal");

    if (access("/bin/journalctl", X_OK) != 0 && access("/usr/bin/journalctl", X_OK) != 0) {
        printf(C_YELLOW "journalctl غير موجود على هذا النظام.\n" C_RESET);
        return;
    }
    if (!is_root()) {
        printf(C_RED "تحتاج صلاحيات root لتقليم الـ journal (شغّل الأداة بـ sudo).\n" C_RESET);
        return;
    }

    char cmd[256];
    snprintf(cmd, sizeof(cmd), "journalctl --vacuum-time=%dd", g_opt.age_days);

    if (g_opt.dry_run) {
        printf(C_CYAN "[محاكاة] كان سيتم تنفيذ: %s\n" C_RESET, cmd);
        return;
    }
    if (!confirm("متابعة تقليم سجلات journal الأقدم من المدة المحددة؟")) {
        printf(C_YELLOW "تم التخطي.\n" C_RESET);
        return;
    }
    printf(C_GRAY "تنفيذ: %s\n" C_RESET, cmd);
    if (system(cmd) != 0) {
        printf(C_RED "تعذر تنفيذ الأمر بشكل كامل.\n" C_RESET);
    }
}

/* ---------- القائمة التفاعلية ---------- */
static void interactive_menu(void) {
    printf(C_BOLD C_CYAN "\n===== tanzeef - أداة تنظيف النظام =====" C_RESET "\n");
    printf("الوضع الحالي: %s | حد العمر: %d يوم | صلاحيات: %s\n\n",
           g_opt.dry_run ? "محاكاة (dry-run)" : "تنفيذ فعلي",
           g_opt.age_days,
           is_root() ? "root" : "مستخدم عادي");

    printf("1) تنظيف الملفات المؤقتة (/tmp, /var/tmp)\n");
    printf("2) تنظيف كاش مدير الحزم\n");
    printf("3) تنظيف كاش المستخدم (~/.cache)\n");
    printf("4) تنظيف السجلات القديمة (/var/log)\n");
    printf("5) تقليم journal (systemd)\n");
    printf("6) تنظيف كل شيء\n");
    printf("0) خروج\n");
    printf(C_YELLOW "اختر: " C_RESET);

    char line[16];
    if (!fgets(line, sizeof(line), stdin)) return;
    int choice = atoi(line);

    switch (choice) {
        case 1: clean_tmp(); break;
        case 2: clean_pkgcache(); break;
        case 3: clean_usercache(); break;
        case 4: clean_logs(); break;
        case 5: clean_journal(); break;
        case 6:
            clean_tmp();
            clean_pkgcache();
            clean_usercache();
            clean_logs();
            clean_journal();
            break;
        case 0:
        default:
            printf("خروج.\n");
            return;
    }
}

/* ---------- المساعدة ---------- */
static void print_help(const char *prog) {
    printf("tanzeef - أداة تنظيف الكاش والسجلات لأنظمة لينكس\n\n");
    printf("الاستخدام: %s [خيارات]\n\n", prog);
    printf("الخيارات:\n");
    printf("  --tmp            تنظيف /tmp و /var/tmp\n");
    printf("  --pkg-cache      تنظيف كاش مدير الحزم (apt/dnf/pacman)\n");
    printf("  --user-cache     تنظيف ~/.cache\n");
    printf("  --logs           تنظيف السجلات القديمة في /var/log\n");
    printf("  --journal        تقليم systemd journal\n");
    printf("  --all            تنفيذ كل ما سبق\n");
    printf("  --days N         عمر الملفات بالأيام قبل الحذف (افتراضي: 7)\n");
    printf("  --dry-run        عرض ما سيتم حذفه دون حذف فعلي\n");
    printf("  --yes            عدم السؤال، الموافقة التلقائية\n");
    printf("  --help           عرض هذه الرسالة\n\n");
    printf("بدون خيارات: يفتح قائمة تفاعلية.\n");
}

int main(int argc, char **argv) {
    g_opt.age_days = 7;

    int any_flag = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_help(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--tmp") == 0) { g_opt.do_tmp = 1; any_flag = 1; }
        else if (strcmp(argv[i], "--pkg-cache") == 0) { g_opt.do_pkgcache = 1; any_flag = 1; }
        else if (strcmp(argv[i], "--user-cache") == 0) { g_opt.do_usercache = 1; any_flag = 1; }
        else if (strcmp(argv[i], "--logs") == 0) { g_opt.do_logs = 1; any_flag = 1; }
        else if (strcmp(argv[i], "--journal") == 0) { g_opt.do_journal = 1; any_flag = 1; }
        else if (strcmp(argv[i], "--all") == 0) {
            g_opt.do_tmp = g_opt.do_pkgcache = g_opt.do_usercache = g_opt.do_logs = g_opt.do_journal = 1;
            any_flag = 1;
        } else if (strcmp(argv[i], "--dry-run") == 0) { g_opt.dry_run = 1; }
        else if (strcmp(argv[i], "--yes") == 0) { g_opt.assume_yes = 1; }
        else if (strcmp(argv[i], "--days") == 0 && i + 1 < argc) { g_opt.age_days = atoi(argv[++i]); }
        else {
            fprintf(stderr, C_RED "خيار غير معروف: %s\n" C_RESET, argv[i]);
            print_help(argv[0]);
            return 1;
        }
    }

    if (!any_flag) {
        interactive_menu();
    } else {
        if (g_opt.do_tmp) clean_tmp();
        if (g_opt.do_pkgcache) clean_pkgcache();
        if (g_opt.do_usercache) clean_usercache();
        if (g_opt.do_logs) clean_logs();
        if (g_opt.do_journal) clean_journal();
    }

    char hbuf[32];
    human_size(g_total_freed, hbuf, sizeof(hbuf));
    printf(C_BOLD C_GREEN "\n===== الملخص: تم تحرير %s عبر %lu ملف =====" C_RESET "\n\n",
           hbuf, g_files_removed);

    return 0;
}
