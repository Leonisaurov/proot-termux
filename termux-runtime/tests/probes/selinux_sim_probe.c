/* Bionic probe for the simulated libselinux preload. Prints deterministic
 * KEY=value lines; built with the Android NDK and run inside the fast
 * backend with --selinux simulated. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern int is_selinux_enabled(void);
extern int is_selinux_mls_enabled(void);
extern int security_getenforce(void);
extern int getcon(char **con);
extern int lgetfilecon(const char *path, char **con);
extern int setfilecon(const char *path, const char *con);
extern void freecon(char *con);
extern int security_check_context(const char *con);
extern int selinux_check_access(const char *scon, const char *tcon, const char *tclass,
                                const char *perm, void *auditdata);
extern void *selabel_open(unsigned int backend, const void *opts, unsigned nopts);
extern int selabel_lookup(void *h, char **con, const char *key, int type);
extern void selabel_close(void *h);
extern int matchpathcon_init(const char *path);
extern int matchpathcon(const char *path, mode_t mode, char **con);
extern void matchpathcon_fini(void);
extern int selinux_android_restorecon(const char *file, unsigned int flags) __attribute__((weak));

static void print_con(const char *key, const char *path) {
    char *con = NULL;
    errno = 0;
    int rc = lgetfilecon(path, &con);
    if (rc >= 0) {
        printf("%s=%s\n", key, con);
        freecon(con);
    } else {
        printf("%s=ERR:%d\n", key, errno);
    }
}

int main(void) {
    char *con = NULL;
    printf("enabled=%d\n", is_selinux_enabled());
    printf("mls=%d\n", is_selinux_mls_enabled());
    printf("enforce=%d\n", security_getenforce());
    if (getcon(&con) == 0) {
        printf("context=%s\n", con);
        freecon(con);
    } else {
        printf("context=ERR:%d\n", errno);
    }
    print_con("linker", "/system/bin/linker64");
    print_con("libc", "/system/lib64/libc.so");
    print_con("bash", "/data/data/com.termux/files/usr/bin/bash");
    print_con("devnull", "/dev/null");
    print_con("missing", "/no/such/file");

    void *h = selabel_open(0, NULL, 0);
    if (h) {
        con = NULL;
        if (selabel_lookup(h, &con, "/system/lib64/libc.so", S_IFREG) == 0) {
            printf("selabel_libc=%s\n", con);
            freecon(con);
        } else {
            printf("selabel_libc=ERR:%d\n", errno);
        }
        con = NULL;
        if (selabel_lookup(h, &con, "/system/bin/linker64", S_IFREG) == 0) {
            printf("selabel_linker=%s\n", con);
            freecon(con);
        } else {
            printf("selabel_linker=ERR:%d\n", errno);
        }
        con = NULL;
        if (selabel_lookup(h, &con, "/data/data/com.termux/files/usr/bin/bash", S_IFREG) == 0) {
            printf("selabel_bash=%s\n", con);
            freecon(con);
        } else {
            printf("selabel_bash=ERR:%d\n", errno);
        }
        con = NULL;
        errno = 0;
        if (selabel_lookup(h, &con, "/no/such/file", S_IFREG) == 0)
            printf("selabel_missing=UNEXPECTED\n");
        else
            printf("selabel_missing=ERR:%d\n", errno);
        selabel_close(h);
    } else {
        printf("selabel_open=ERR:%d\n", errno);
    }
    if (matchpathcon_init(NULL) == 0) {
        con = NULL;
        if (matchpathcon("/data/local/tmp/x", S_IFREG, &con) == 0) {
            printf("matchpath=/data/local/tmp/x->%s\n", con);
            freecon(con);
        } else {
            printf("matchpath=ERR:%d\n", errno);
        }
        con = NULL;
        if (matchpathcon("/system/bin/linker64", S_IFREG, &con) == 0) {
            printf("matchpath_linker=%s\n", con);
            freecon(con);
        } else {
            printf("matchpath_linker=ERR:%d\n", errno);
        }
        matchpathcon_fini();
    } else {
        printf("matchpath_init=ERR:%d\n", errno);
    }
    printf("check_valid=%d\n",
           security_check_context("u:r:untrusted_app_27:s0:c1,c256,c512,c768"));
    errno = 0;
    printf("check_invalid=%d errno=%d\n",
           security_check_context("u:r:untrusted_app_27:s0:bogus"), errno);
    {
        char *cur = NULL;
        if (getcon(&cur) == 0) {
            const char *tdata = "u:object_r:app_data_file:s0:c1,c256,c512,c768";
            const char *tsys = "u:object_r:system_file:s0";
            printf("access_read_data=%d\n",
                   selinux_check_access(cur, tdata, "file", "read", NULL));
            errno = 0;
            printf("access_link_data=%d errno=%d\n",
                   selinux_check_access(cur, tdata, "file", "link", NULL), errno);
            printf("access_read_system=%d\n",
                   selinux_check_access(cur, tsys, "file", "read", NULL));
            printf("access_write_data=%d\n",
                   selinux_check_access(cur, tdata, "file", "write", NULL));
            printf("access_exec_data=%d\n",
                   selinux_check_access(cur, tdata, "file", "execute_no_trans", NULL));
            errno = 0;
            printf("access_read_rootfs_dir=%d errno=%d\n",
                   selinux_check_access(cur, "u:object_r:rootfs:s0", "dir", "read", NULL), errno);
            errno = 0;
            printf("access_unknown_type=%d errno=%d\n",
                   selinux_check_access(cur, "u:object_r:no_such_type:s0", "file", "read", NULL),
                   errno);
            errno = 0;
            printf("access_unknown_class=%d errno=%d\n",
                   selinux_check_access(cur, tdata, "bogus_class", "read", NULL), errno);
            errno = 0;
            printf("access_unknown_perm=%d errno=%d\n",
                   selinux_check_access(cur, tdata, "file", "bogus_perm", NULL), errno);
            errno = 0;
            printf("access_unknown_domain=%d errno=%d\n",
                   selinux_check_access("u:r:no_such_domain:s0", tdata, "file", "read", NULL), errno);
            freecon(cur);
        } else {
            printf("access_context=ERR\n");
        }
    }

    const char *tmp = "/data/data/com.termux/files/usr/tmp/tr-sim-probe-file";
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
        close(fd);
        print_con("tmp_before", tmp);
        int rc = setfilecon(tmp, "u:object_r:shell_data_file:s0");
        printf("setfilecon=%d\n", rc);
        print_con("tmp_after_set", tmp);
        errno = 0;
        printf("setfilecon_invalid=%d errno=%d\n",
               setfilecon(tmp, "u:object_r:no_such_type:s0"), errno);
        print_con("tmp_after_invalid", tmp);
        printf("restorecon=%d\n",
               selinux_android_restorecon ? selinux_android_restorecon(tmp, 0) : -999);
        print_con("tmp_after_restore", tmp);
        unlink(tmp);
    } else {
        printf("tmp_open=ERR:%d\n", errno);
    }
    return 0;
}
