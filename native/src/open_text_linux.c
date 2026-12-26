#include <fcntl.h>
#include <gio/gio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { max_document_bytes = 4 * 1024 * 1024 };

static gboolean same_file(const struct stat *left, const struct stat *right) {
    return left->st_dev == right->st_dev && left->st_ino == right->st_ino;
}

static gboolean has_same_contents(int fd, const struct stat *original, const char *expected) {
    g_autoptr(GChecksum) hash = g_checksum_new(G_CHECKSUM_SHA256);
    g_autoptr(GByteArray) data = g_byte_array_sized_new(original->st_size);
    guint8 buffer[8192];
    while (TRUE) {
        ssize_t count = read(fd, buffer, sizeof(buffer));
        if (count < 0)
            return FALSE;
        if (count == 0)
            break;
        if (data->len + (size_t)count > max_document_bytes || memchr(buffer, '\0', count))
            return FALSE;
        g_checksum_update(hash, buffer, count);
        g_byte_array_append(data, buffer, count);
    }
    return data->len == (size_t)original->st_size &&
           (data->len == 0 || g_utf8_validate((const char *)data->data, data->len, NULL)) &&
           strcmp(g_checksum_get_string(hash), expected) == 0;
}

int main(int argc, char **argv) {
    // Run from a directory already verified by the caller. Only one local basename
    // and a caller-approved text MIME type may be passed to an installed handler.
    if (argc != 5 || argv[1][0] != '/' || !argv[2][0] || strchr(argv[2], '/') ||
        !strcmp(argv[2], ".") || !strcmp(argv[2], "..") ||
        (strcmp(argv[3], "text/plain") && strcmp(argv[3], "text/markdown")) ||
        strlen(argv[4]) != 64)
        return 2;

    g_autoptr(GAppInfo) application = g_app_info_get_default_for_type(argv[3], FALSE);
    if (!application && strcmp(argv[3], "text/plain"))
        application = g_app_info_get_default_for_type("text/plain", FALSE);
    if (!application)
        return 1;

    struct stat root, named_root, original, named_file;
    if (stat(".", &root) != 0 || lstat(argv[1], &named_root) != 0 ||
        !same_file(&root, &named_root))
        return 1;
    int fd = open(argv[2], O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0)
        return 1;
    gboolean valid = fstat(fd, &original) == 0 && S_ISREG(original.st_mode) &&
                     (original.st_mode & 0111) == 0 && original.st_size >= 0 &&
                     original.st_size <= max_document_bytes &&
                     has_same_contents(fd, &original, argv[4]) &&
                     lstat(argv[2], &named_file) == 0 && same_file(&original, &named_file) &&
                     lstat(argv[1], &named_root) == 0 && same_file(&root, &named_root);
    if (!valid) {
        close(fd);
        return 1;
    }

    g_autofree char *path = g_build_filename(argv[1], argv[2], NULL);
    g_autoptr(GFile) file = g_file_new_for_path(path);
    GList document = { .data = file };
    gboolean opened = g_app_info_launch(application, &document, NULL, NULL);
    close(fd);
    return opened ? 0 : 1;
}
