/*
 * asiwin_qcow2_raw.c — Self-contained, zero-Homebrew QCOW2 (v2/v3) to RAW converter
 *
 * Links ONLY against macOS system libraries:
 *   /usr/lib/libz.1.dylib
 *   /usr/lib/libSystem.B.dylib
 *
 * Usage:
 *   asiwin-qcow2-raw convert [-p] [-f qcow2] [-O raw] <source.qcow2> <destination>
 *   asiwin-qcow2-raw info <source.qcow2>
 *   asiwin-qcow2-raw --version
 *
 * Supported destinations:
 *   - Regular file path (created/truncated)
 *   - "-" (raw stream to stdout, for SHA-256 verification / piping)
 *   - "/dev/rdiskNsM" or "/dev/diskNsM" (raw partition slice; verifies capacity)
 *   - "/Volumes/WIN11" (safely resolves backing /dev/rdiskNsM via statfs,
 *     verifies it is a mounted WIN11 slice and never a protected macOS slice,
 *     cleanly unmounts it to prevent EBUSY, verifies capacity, and writes raw)
 */

#define _DARWIN_C_SOURCE 1

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/disk.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#define ASIWIN_QCOW2_VERSION_STR "1.0.0"

#define QCOW2_MAGIC                0x514649fbU /* "QFI\xfb" */
#define QCOW2_OFLAG_COMPRESSED     (1ULL << 62)
#define QCOW2_OFLAG_ZERO           (1ULL << 0)
#define QCOW2_L1_OFFSET_MASK       0x00fffffffffffe00ULL
#define QCOW2_L2_OFFSET_MASK       0x00fffffffffffe00ULL

#define QCOW2_INCOMPAT_DIRTY_BIT   (1ULL << 0)
#define QCOW2_INCOMPAT_CORRUPT_BIT (1ULL << 1)
#define QCOW2_INCOMPAT_DATA_FILE   (1ULL << 2)
#define QCOW2_INCOMPAT_COMPRESSION (1ULL << 3)
#define QCOW2_INCOMPAT_EXTL2       (1ULL << 4)
#define QCOW2_INCOMPAT_KNOWN_MASK  (QCOW2_INCOMPAT_DIRTY_BIT | \
                                    QCOW2_INCOMPAT_CORRUPT_BIT | \
                                    QCOW2_INCOMPAT_DATA_FILE | \
                                    QCOW2_INCOMPAT_COMPRESSION | \
                                    QCOW2_INCOMPAT_EXTL2)

#define IO_BUFFER_SIZE             (4U * 1024U * 1024U) /* 4 MiB page-aligned I/O buffer */
#define IO_BUFFER_ALIGN            4096U

typedef struct {
    uint32_t version;
    uint32_t cluster_bits;
    uint64_t cluster_size;
    uint64_t virtual_size;
    uint32_t crypt_method;
    uint32_t l1_size;
    uint64_t l1_table_offset;
    uint64_t incompat_features;
    uint32_t header_length;
    uint8_t  compression_type;
    bool     extended_l2;
    uint32_t l2_entry_size;
    uint64_t l2_entries;
    uint32_t csize_shift;
    uint64_t csize_mask;
    uint64_t file_size;
} qcow2_header_t;

static inline uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |
           ((uint32_t)p[3]);
}

static inline uint64_t rd_be64(const uint8_t *p) {
    return ((uint64_t)rd_be32(p) << 32) | (uint64_t)rd_be32(p + 4);
}

static ssize_t pread_all(int fd, void *buf, size_t len, uint64_t off) {
    uint8_t *dst = (uint8_t *)buf;
    size_t total = 0;
    while (total < len) {
        ssize_t n = pread(fd, dst + total, len - total, (off_t)(off + total));
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) {
            break; /* EOF */
        }
        total += (size_t)n;
    }
    return (ssize_t)total;
}

static int write_all(int fd, const void *buf, size_t len) {
    const uint8_t *src = (const uint8_t *)buf;
    size_t total = 0;
    while (total < len) {
        ssize_t n = write(fd, src + total, len - total);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) {
            errno = EIO;
            return -1;
        }
        total += (size_t)n;
    }
    return 0;
}

static int qcow2_parse_header(int fd, qcow2_header_t *hdr) {
    memset(hdr, 0, sizeof(*hdr));

    struct stat st;
    if (fstat(fd, &st) != 0) {
        fprintf(stderr, "asiwin-qcow2-raw: fstat source failed: %s\n", strerror(errno));
        return -1;
    }
    if (st.st_size < 72) {
        fprintf(stderr, "asiwin-qcow2-raw: source file too small (%lld bytes) to be QCOW2\n",
                (long long)st.st_size);
        return -1;
    }
    hdr->file_size = (uint64_t)st.st_size;

    uint8_t raw[112];
    memset(raw, 0, sizeof(raw));
    size_t to_read = hdr->file_size < sizeof(raw) ? (size_t)hdr->file_size : sizeof(raw);
    ssize_t n = pread_all(fd, raw, to_read, 0);
    if (n < 72) {
        fprintf(stderr, "asiwin-qcow2-raw: failed reading QCOW2 header\n");
        return -1;
    }

    uint32_t magic = rd_be32(raw + 0);
    if (magic != QCOW2_MAGIC) {
        fprintf(stderr, "asiwin-qcow2-raw: invalid QCOW2 magic 0x%08x (expected 0x514649fb)\n", magic);
        return -1;
    }

    hdr->version = rd_be32(raw + 4);
    if (hdr->version != 2 && hdr->version != 3) {
        fprintf(stderr, "asiwin-qcow2-raw: unsupported QCOW2 version %u (supported: 2, 3)\n", hdr->version);
        return -1;
    }

    uint64_t backing_off  = rd_be64(raw + 8);
    uint32_t backing_size = rd_be32(raw + 16);
    if (backing_off != 0 || backing_size != 0) {
        fprintf(stderr, "asiwin-qcow2-raw: backing files are not supported (backing_size=%u)\n", backing_size);
        return -1;
    }

    hdr->cluster_bits = rd_be32(raw + 20);
    if (hdr->cluster_bits < 9 || hdr->cluster_bits > 21) {
        fprintf(stderr, "asiwin-qcow2-raw: invalid cluster_bits=%u (must be 9..21)\n", hdr->cluster_bits);
        return -1;
    }
    hdr->cluster_size = 1ULL << hdr->cluster_bits;
    hdr->virtual_size = rd_be64(raw + 24);
    hdr->crypt_method = rd_be32(raw + 32);
    if (hdr->crypt_method != 0) {
        fprintf(stderr, "asiwin-qcow2-raw: encrypted QCOW2 images are not supported (crypt_method=%u)\n",
                hdr->crypt_method);
        return -1;
    }

    hdr->l1_size         = rd_be32(raw + 36);
    hdr->l1_table_offset = rd_be64(raw + 40);

    if (hdr->version >= 3) {
        if (n < 104) {
            fprintf(stderr, "asiwin-qcow2-raw: truncated QCOW2 v3 header (%zd bytes)\n", n);
            return -1;
        }
        hdr->incompat_features = rd_be64(raw + 72);
        hdr->header_length     = rd_be32(raw + 100);
        if (hdr->header_length < 104) {
            fprintf(stderr, "asiwin-qcow2-raw: invalid v3 header_length=%u\n", hdr->header_length);
            return -1;
        }
        if (hdr->incompat_features & QCOW2_INCOMPAT_CORRUPT_BIT) {
            fprintf(stderr, "asiwin-qcow2-raw: source QCOW2 image is marked CORRUPT\n");
            return -1;
        }
        if (hdr->incompat_features & QCOW2_INCOMPAT_DATA_FILE) {
            fprintf(stderr, "asiwin-qcow2-raw: external data file QCOW2 feature is not supported\n");
            return -1;
        }
        if (hdr->incompat_features & ~QCOW2_INCOMPAT_KNOWN_MASK) {
            fprintf(stderr, "asiwin-qcow2-raw: unknown incompatible QCOW2 features 0x%" PRIx64 "\n",
                    hdr->incompat_features);
            return -1;
        }
        if (hdr->incompat_features & QCOW2_INCOMPAT_COMPRESSION) {
            if (hdr->header_length < 105 || n < 105) {
                fprintf(stderr, "asiwin-qcow2-raw: missing compression_type byte in v3 header\n");
                return -1;
            }
            hdr->compression_type = raw[104];
            if (hdr->compression_type != 0) {
                fprintf(stderr, "asiwin-qcow2-raw: unsupported compression_type=%u (only zlib=0 is supported)\n",
                        hdr->compression_type);
                return -1;
            }
        }
        hdr->extended_l2 = (hdr->incompat_features & QCOW2_INCOMPAT_EXTL2) != 0;
    } else {
        hdr->header_length = 72;
        hdr->extended_l2 = false;
    }

    hdr->l2_entry_size = hdr->extended_l2 ? 16U : 8U;
    hdr->l2_entries    = hdr->cluster_size / hdr->l2_entry_size;
    hdr->csize_shift   = 62U - (hdr->cluster_bits - 8U);
    hdr->csize_mask    = (1ULL << (hdr->cluster_bits - 8U)) - 1ULL;

    if (hdr->l1_size > 0) {
        uint64_t l1_bytes = (uint64_t)hdr->l1_size * 8ULL;
        if (hdr->l1_table_offset > hdr->file_size || l1_bytes > hdr->file_size - hdr->l1_table_offset) {
            fprintf(stderr, "asiwin-qcow2-raw: L1 table extends beyond EOF\n");
            return -1;
        }
    }

    return 0;
}

static bool is_valid_slice_dev(const char *dev, int *out_disk_num, int *out_slice_num) {
    /* Accepts /dev/diskNsM or /dev/rdiskNsM strictly */
    const char *p = NULL;
    if (strncmp(dev, "/dev/rdisk", 10) == 0) {
        p = dev + 10;
    } else if (strncmp(dev, "/dev/disk", 9) == 0) {
        p = dev + 9;
    } else {
        return false;
    }
    if (!isdigit((unsigned char)*p)) return false;
    int disk_num = 0;
    while (isdigit((unsigned char)*p)) {
        disk_num = disk_num * 10 + (*p - '0');
        p++;
    }
    if (*p != 's') return false;
    p++;
    if (!isdigit((unsigned char)*p)) return false;
    int slice_num = 0;
    while (isdigit((unsigned char)*p)) {
        slice_num = slice_num * 10 + (*p - '0');
        p++;
    }
    if (*p != '\0') return false;
    if (out_disk_num) *out_disk_num = disk_num;
    if (out_slice_num) *out_slice_num = slice_num;
    return true;
}

/*
 * Resolves a destination path safely:
 * - "-" => stdout
 * - "/Volumes/WIN11" => verifies mounted WIN11 slice, refuses macOS/APFS slices,
 *   unmounts cleanly to avoid EBUSY, opens "/dev/rdiskNsM"
 * - "/dev/diskNsM" or "/dev/rdiskNsM" => opens raw device (refuses disk0s1..3),
 *   verifies block capacity >= virtual_size
 * - Regular file => O_WRONLY | O_CREAT | O_TRUNC
 */
static int open_destination(
    const char *dst_arg,
    uint64_t virtual_size,
    int *out_fd,
    bool *out_is_device,
    uint32_t *out_block_size,
    char *resolved_desc,
    size_t resolved_desc_len
) {
    *out_fd = -1;
    *out_is_device = false;
    *out_block_size = 512U;

    if (strcmp(dst_arg, "-") == 0) {
        *out_fd = STDOUT_FILENO;
        snprintf(resolved_desc, resolved_desc_len, "<stdout>");
        return 0;
    }

    char dev_path[PATH_MAX];
    dev_path[0] = '\0';

    if (strncmp(dst_arg, "/Volumes/", 9) == 0) {
        /* Strip trailing slashes */
        char clean_vol[PATH_MAX];
        snprintf(clean_vol, sizeof(clean_vol), "%s", dst_arg);
        size_t len = strlen(clean_vol);
        while (len > 1 && clean_vol[len - 1] == '/') {
            clean_vol[--len] = '\0';
        }

        /* Safety gate: ONLY exact /Volumes/WIN11 mountpoint is allowed for raw overwrite */
        if (strcasecmp(clean_vol, "/Volumes/WIN11") != 0) {
            fprintf(stderr,
                    "asiwin-qcow2-raw: SAFETY REFUSAL: raw volume target must be strictly /Volumes/WIN11 (got '%s')\n",
                    clean_vol);
            return -1;
        }

        struct statfs sfs;
        if (statfs(clean_vol, &sfs) != 0) {
            fprintf(stderr, "asiwin-qcow2-raw: statfs('%s') failed: %s\n", clean_vol, strerror(errno));
            return -1;
        }
        if (strcasecmp(sfs.f_mntonname, clean_vol) != 0) {
            fprintf(stderr,
                    "asiwin-qcow2-raw: SAFETY REFUSAL: '%s' is not an active mountpoint (mounted on '%s')\n",
                    clean_vol, sfs.f_mntonname);
            return -1;
        }
        if (strcasecmp(sfs.f_fstypename, "apfs") == 0) {
            fprintf(stderr, "asiwin-qcow2-raw: SAFETY REFUSAL: target '%s' is APFS (%s)\n",
                    clean_vol, sfs.f_mntfromname);
            return -1;
        }

        int disk_num = -1, slice_num = -1;
        if (!is_valid_slice_dev(sfs.f_mntfromname, &disk_num, &slice_num)) {
            fprintf(stderr, "asiwin-qcow2-raw: SAFETY REFUSAL: unexpected backing device '%s'\n",
                    sfs.f_mntfromname);
            return -1;
        }
        if (disk_num == 0 && slice_num <= 3) {
            fprintf(stderr, "asiwin-qcow2-raw: SAFETY REFUSAL: refusing to overwrite protected internal slice %s\n",
                    sfs.f_mntfromname);
            return -1;
        }

        snprintf(dev_path, sizeof(dev_path), "/dev/rdisk%ds%d", disk_num, slice_num);
        fprintf(stderr, "[asiwin-qcow2-raw] Resolved %s -> %s (%s), unmounting before raw write...\n",
                clean_vol, dev_path, sfs.f_fstypename);

        bool unmounted = false;
        for (int attempt = 0; attempt < 5; attempt++) {
            int flags = (attempt >= 2) ? MNT_FORCE : 0;
            if (unmount(clean_vol, flags) == 0) {
                unmounted = true;
                break;
            }
            if (errno == EINVAL || errno == ENOENT) {
                unmounted = true;
                break;
            }
            usleep(300000);
        }
        if (!unmounted) {
            fprintf(stderr, "asiwin-qcow2-raw: failed to unmount %s before raw write: %s\n",
                    clean_vol, strerror(errno));
            return -1;
        }
    } else if (strncmp(dst_arg, "/dev/", 5) == 0) {
        int disk_num = -1, slice_num = -1;
        if (!is_valid_slice_dev(dst_arg, &disk_num, &slice_num)) {
            fprintf(stderr, "asiwin-qcow2-raw: SAFETY REFUSAL: device target must be a partition slice /dev/rdiskNsM (got '%s')\n",
                    dst_arg);
            return -1;
        }
        if (disk_num == 0 && slice_num <= 3) {
            fprintf(stderr, "asiwin-qcow2-raw: SAFETY REFUSAL: refusing to overwrite protected internal slice %s\n",
                    dst_arg);
            return -1;
        }
        snprintf(dev_path, sizeof(dev_path), "/dev/rdisk%ds%d", disk_num, slice_num);
    }

    if (dev_path[0] != '\0') {
        int fd = -1;
        for (int attempt = 0; attempt < 5; attempt++) {
            fd = open(dev_path, O_RDWR);
            if (fd >= 0) break;
            if (errno != EBUSY) break;
            usleep(300000);
        }
        if (fd < 0) {
            fprintf(stderr, "asiwin-qcow2-raw: open('%s') failed: %s\n", dev_path, strerror(errno));
            return -1;
        }

        uint32_t blk_size = 0;
        uint64_t blk_count = 0;
        if (ioctl(fd, DKIOCGETBLOCKSIZE, &blk_size) != 0 ||
            ioctl(fd, DKIOCGETBLOCKCOUNT, &blk_count) != 0 ||
            blk_size == 0 || blk_count == 0) {
            fprintf(stderr, "asiwin-qcow2-raw: failed querying geometry of %s: %s\n",
                    dev_path, strerror(errno));
            close(fd);
            return -1;
        }

        uint64_t dev_bytes = blk_count * (uint64_t)blk_size;
        if (dev_bytes < virtual_size) {
            fprintf(stderr,
                    "asiwin-qcow2-raw: destination %s is too small (%" PRIu64 " bytes < image %" PRIu64 " bytes)\n",
                    dev_path, dev_bytes, virtual_size);
            close(fd);
            return -1;
        }

        *out_fd = fd;
        *out_is_device = true;
        *out_block_size = blk_size;
        snprintf(resolved_desc, resolved_desc_len, "%s (%" PRIu64 " bytes, %uB sectors)",
                 dev_path, dev_bytes, blk_size);
        return 0;
    }

    /* Regular file destination */
    int fd = open(dst_arg, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        fprintf(stderr, "asiwin-qcow2-raw: open('%s') failed: %s\n", dst_arg, strerror(errno));
        return -1;
    }
    *out_fd = fd;
    *out_is_device = false;
    *out_block_size = 512U;
    snprintf(resolved_desc, resolved_desc_len, "%s", dst_arg);
    return 0;
}

static int inflate_qcow2_cluster(
    const uint8_t *comp_buf,
    size_t comp_len,
    uint8_t *out_buf,
    size_t cluster_size
) {
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    /* Raw deflate stream (-15 handles QEMU's -12 windowBits and all deflate windows <= 32 KiB) */
    if (inflateInit2(&zs, -15) != Z_OK) {
        fprintf(stderr, "asiwin-qcow2-raw: inflateInit2 failed\n");
        return -1;
    }

    zs.next_in   = (Bytef *)comp_buf;
    zs.avail_in  = (uInt)comp_len;
    zs.next_out  = (Bytef *)out_buf;
    zs.avail_out = (uInt)cluster_size;

    int rc = inflate(&zs, Z_FINISH);
    size_t produced = (size_t)zs.total_out;
    inflateEnd(&zs);

    /*
     * QEMU's qcow2_zlib_decompress treats Z_STREAM_END OR (avail_out == 0 && (Z_OK || Z_BUF_ERROR))
     * as valid because QCOW2 stops decompression as soon as one full cluster is produced.
     */
    if (rc == Z_STREAM_END) {
        if (produced < cluster_size) {
            memset(out_buf + produced, 0, cluster_size - produced);
        }
        return 0;
    }
    if ((rc == Z_OK || rc == Z_BUF_ERROR) && produced == cluster_size) {
        return 0;
    }

    fprintf(stderr,
            "asiwin-qcow2-raw: zlib inflate error rc=%d (produced=%zu / %zu, comp_len=%zu)\n",
            rc, produced, cluster_size, comp_len);
    return -1;
}

typedef struct {
    int      fd;
    bool     is_device;
    uint32_t block_size;
    uint8_t *buf;
    size_t   cap;
    size_t   used;
} buffered_writer_t;

static int bw_flush(buffered_writer_t *bw, bool final_flush) {
    if (bw->used == 0) return 0;
    size_t write_len = bw->used;
    if (bw->is_device && final_flush && bw->block_size > 0) {
        size_t rem = write_len % bw->block_size;
        if (rem != 0) {
            size_t pad = bw->block_size - rem;
            if (write_len + pad > bw->cap) {
                fprintf(stderr, "asiwin-qcow2-raw: internal alignment overflow\n");
                return -1;
            }
            memset(bw->buf + write_len, 0, pad);
            write_len += pad;
        }
    }
    if (write_all(bw->fd, bw->buf, write_len) != 0) {
        fprintf(stderr, "asiwin-qcow2-raw: write failed: %s\n", strerror(errno));
        return -1;
    }
    bw->used = 0;
    return 0;
}

static int bw_append(buffered_writer_t *bw, const uint8_t *data, size_t len) {
    while (len > 0) {
        size_t space = bw->cap - bw->used;
        size_t chunk = (len < space) ? len : space;
        memcpy(bw->buf + bw->used, data, chunk);
        bw->used += chunk;
        data += chunk;
        len -= chunk;
        if (bw->used == bw->cap) {
            if (bw_flush(bw, false) != 0) return -1;
        }
    }
    return 0;
}

static int bw_append_zeros(buffered_writer_t *bw, uint64_t count) {
    while (count > 0) {
        size_t space = bw->cap - bw->used;
        size_t chunk = (count < (uint64_t)space) ? (size_t)count : space;
        memset(bw->buf + bw->used, 0, chunk);
        bw->used += chunk;
        count -= chunk;
        if (bw->used == bw->cap) {
            if (bw_flush(bw, false) != 0) return -1;
        }
    }
    return 0;
}

static int cmd_info(const char *src_path) {
    int fd = open(src_path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "asiwin-qcow2-raw: open('%s') failed: %s\n", src_path, strerror(errno));
        return 1;
    }
    qcow2_header_t hdr;
    int rc = qcow2_parse_header(fd, &hdr);
    close(fd);
    if (rc != 0) return 1;

    printf("image: %s\n", src_path);
    printf("file format: qcow2\n");
    printf("compat: %s\n", hdr.version == 3 ? "1.1" : "0.10");
    printf("virtual size: %" PRIu64 " bytes (%.2f GiB)\n",
           hdr.virtual_size, (double)hdr.virtual_size / (1024.0 * 1024.0 * 1024.0));
    printf("disk size: %" PRIu64 " bytes (%.2f GiB)\n",
           hdr.file_size, (double)hdr.file_size / (1024.0 * 1024.0 * 1024.0));
    printf("cluster_size: %" PRIu64 "\n", hdr.cluster_size);
    printf("extended_l2: %s\n", hdr.extended_l2 ? "true" : "false");
    printf("compression_type: zlib\n");
    return 0;
}

static int cmd_convert(const char *src_path, const char *dst_arg, bool show_progress) {
    int src_fd = open(src_path, O_RDONLY);
    if (src_fd < 0) {
        fprintf(stderr, "asiwin-qcow2-raw: open('%s') failed: %s\n", src_path, strerror(errno));
        return 1;
    }
    (void)fcntl(src_fd, F_RDAHEAD, 1);

    qcow2_header_t hdr;
    if (qcow2_parse_header(src_fd, &hdr) != 0) {
        close(src_fd);
        return 1;
    }

    int dst_fd = -1;
    bool is_device = false;
    uint32_t block_size = 512U;
    char dst_desc[PATH_MAX + 64];
    if (open_destination(dst_arg, hdr.virtual_size, &dst_fd, &is_device,
                         &block_size, dst_desc, sizeof(dst_desc)) != 0) {
        close(src_fd);
        return 1;
    }

    if (show_progress && dst_fd != STDOUT_FILENO) {
        printf("[asiwin-qcow2-raw] Converting QCOW2 v%u (%.2f GiB virtual, %" PRIu64 " B clusters) -> %s\n",
               hdr.version,
               (double)hdr.virtual_size / (1024.0 * 1024.0 * 1024.0),
               hdr.cluster_size,
               dst_desc);
        fflush(stdout);
    }

    uint8_t *l1_raw = NULL;
    uint8_t *l2_raw = NULL;
    uint8_t *cluster_buf = NULL;
    uint8_t *comp_buf = NULL;
    uint8_t *io_buf = NULL;
    size_t comp_buf_cap = 0;
    int ret = 1;

    if (hdr.l1_size > 0) {
        size_t l1_bytes = (size_t)hdr.l1_size * 8U;
        l1_raw = (uint8_t *)malloc(l1_bytes);
        if (!l1_raw) {
            fprintf(stderr, "asiwin-qcow2-raw: out of memory allocating L1 table (%zu bytes)\n", l1_bytes);
            goto cleanup;
        }
        if (pread_all(src_fd, l1_raw, l1_bytes, hdr.l1_table_offset) != (ssize_t)l1_bytes) {
            fprintf(stderr, "asiwin-qcow2-raw: failed reading L1 table\n");
            goto cleanup;
        }
    }

    l2_raw = (uint8_t *)malloc((size_t)hdr.cluster_size);
    cluster_buf = (uint8_t *)malloc((size_t)hdr.cluster_size);
    size_t io_cap = IO_BUFFER_SIZE;
    if (io_cap < (size_t)hdr.cluster_size) {
        io_cap = (size_t)hdr.cluster_size;
    }
    if (posix_memalign((void **)&io_buf, IO_BUFFER_ALIGN, io_cap) != 0) {
        io_buf = NULL;
    }
    if (!l2_raw || !cluster_buf || !io_buf) {
        fprintf(stderr, "asiwin-qcow2-raw: out of memory allocating working buffers\n");
        goto cleanup;
    }

    buffered_writer_t bw = {
        .fd = dst_fd,
        .is_device = is_device,
        .block_size = block_size,
        .buf = io_buf,
        .cap = io_cap,
        .used = 0,
    };

    uint64_t total_clusters = (hdr.virtual_size + hdr.cluster_size - 1ULL) / hdr.cluster_size;
    uint64_t bytes_written = 0;
    int last_reported_pct = -1;

    for (uint64_t l1_idx = 0; ; l1_idx++) {
        uint64_t first_cluster = l1_idx * hdr.l2_entries;
        if (first_cluster >= total_clusters) {
            break;
        }

        uint64_t clusters_in_slice = total_clusters - first_cluster;
        if (clusters_in_slice > hdr.l2_entries) {
            clusters_in_slice = hdr.l2_entries;
        }

        uint64_t l2_offset = 0;
        if (l1_idx < hdr.l1_size) {
            uint64_t l1e = rd_be64(l1_raw + l1_idx * 8ULL);
            l2_offset = l1e & QCOW2_L1_OFFSET_MASK;
        }

        if (l2_offset == 0) {
            /* Entire L2 slice is unallocated -> zeros */
            uint64_t remaining_total = hdr.virtual_size - bytes_written;
            uint64_t slice_bytes = clusters_in_slice * hdr.cluster_size;
            if (slice_bytes > remaining_total) {
                slice_bytes = remaining_total;
            }
            if (bw_append_zeros(&bw, slice_bytes) != 0) {
                goto cleanup;
            }
            bytes_written += slice_bytes;
        } else {
            if (l2_offset > hdr.file_size || hdr.cluster_size > hdr.file_size - l2_offset) {
                fprintf(stderr, "asiwin-qcow2-raw: L2 table offset 0x%" PRIx64 " out of range\n", l2_offset);
                goto cleanup;
            }
            if (pread_all(src_fd, l2_raw, (size_t)hdr.cluster_size, l2_offset) != (ssize_t)hdr.cluster_size) {
                fprintf(stderr, "asiwin-qcow2-raw: failed reading L2 table at 0x%" PRIx64 "\n", l2_offset);
                goto cleanup;
            }

            for (uint64_t l2_idx = 0; l2_idx < clusters_in_slice; l2_idx++) {
                uint64_t remaining = hdr.virtual_size - bytes_written;
                size_t out_bytes = (remaining < hdr.cluster_size) ? (size_t)remaining : (size_t)hdr.cluster_size;

                const uint8_t *entry_ptr = l2_raw + l2_idx * hdr.l2_entry_size;
                uint64_t l2e = rd_be64(entry_ptr);

                if ((l2e & QCOW2_OFLAG_COMPRESSED) != 0) {
                    uint64_t coffset = l2e & ((1ULL << hdr.csize_shift) - 1ULL);
                    uint64_t nb_csectors = ((l2e >> hdr.csize_shift) & hdr.csize_mask) + 1ULL;
                    uint64_t csize = nb_csectors * 512ULL - (coffset & 511ULL);

                    if (coffset >= hdr.file_size) {
                        fprintf(stderr, "asiwin-qcow2-raw: compressed cluster offset 0x%" PRIx64 " beyond EOF\n",
                                coffset);
                        goto cleanup;
                    }
                    uint64_t avail_file = hdr.file_size - coffset;
                    if (csize > avail_file) {
                        csize = avail_file;
                    }
                    if (csize == 0 || csize > (16ULL * 1024ULL * 1024ULL)) {
                        fprintf(stderr, "asiwin-qcow2-raw: invalid compressed cluster size %" PRIu64 "\n", csize);
                        goto cleanup;
                    }
                    if (csize > comp_buf_cap) {
                        uint8_t *grown = (uint8_t *)realloc(comp_buf, (size_t)csize);
                        if (!grown) {
                            fprintf(stderr, "asiwin-qcow2-raw: out of memory allocating compressed buffer\n");
                            goto cleanup;
                        }
                        comp_buf = grown;
                        comp_buf_cap = (size_t)csize;
                    }

                    ssize_t got = pread_all(src_fd, comp_buf, (size_t)csize, coffset);
                    if (got <= 0) {
                        fprintf(stderr, "asiwin-qcow2-raw: failed reading compressed cluster at 0x%" PRIx64 "\n",
                                coffset);
                        goto cleanup;
                    }
                    if (inflate_qcow2_cluster(comp_buf, (size_t)got, cluster_buf, (size_t)hdr.cluster_size) != 0) {
                        goto cleanup;
                    }
                    if (bw_append(&bw, cluster_buf, out_bytes) != 0) {
                        goto cleanup;
                    }
                } else {
                    uint64_t host_off = l2e & QCOW2_L2_OFFSET_MASK;
                    bool is_zero_cluster = (!hdr.extended_l2) && ((l2e & QCOW2_OFLAG_ZERO) != 0);

                    if (host_off == 0 || is_zero_cluster) {
                        if (bw_append_zeros(&bw, out_bytes) != 0) {
                            goto cleanup;
                        }
                    } else {
                        ssize_t got = pread_all(src_fd, cluster_buf, (size_t)hdr.cluster_size, host_off);
                        if (got < 0) {
                            fprintf(stderr, "asiwin-qcow2-raw: failed reading cluster at 0x%" PRIx64 ": %s\n",
                                    host_off, strerror(errno));
                            goto cleanup;
                        }
                        if ((size_t)got < (size_t)hdr.cluster_size) {
                            memset(cluster_buf + got, 0, (size_t)hdr.cluster_size - (size_t)got);
                        }

                        if (hdr.extended_l2) {
                            uint64_t bitmap = rd_be64(entry_ptr + 8);
                            uint32_t alloc_mask = (uint32_t)(bitmap & 0xffffffffULL);
                            uint32_t zero_mask  = (uint32_t)(bitmap >> 32);
                            size_t sc_size = (size_t)(hdr.cluster_size / 32ULL);
                            for (uint32_t sc = 0; sc < 32U; sc++) {
                                bool sc_alloc = (alloc_mask & (1U << sc)) != 0;
                                bool sc_zero  = (zero_mask & (1U << sc)) != 0;
                                if (!sc_alloc || sc_zero) {
                                    memset(cluster_buf + (size_t)sc * sc_size, 0, sc_size);
                                }
                            }
                        }

                        if (bw_append(&bw, cluster_buf, out_bytes) != 0) {
                            goto cleanup;
                        }
                    }
                }

                bytes_written += out_bytes;

                if (show_progress && dst_fd != STDOUT_FILENO && hdr.virtual_size > 0) {
                    int pct = (int)((bytes_written * 100ULL) / hdr.virtual_size);
                    if (pct >= last_reported_pct + 2 || (pct == 100 && last_reported_pct != 100)) {
                        printf("    (%3d.00/100%%)\n", pct);
                        fflush(stdout);
                        last_reported_pct = pct;
                    }
                }
            }
        }

        if (show_progress && dst_fd != STDOUT_FILENO && hdr.virtual_size > 0) {
            int pct = (int)((bytes_written * 100ULL) / hdr.virtual_size);
            if (pct >= last_reported_pct + 2 || (pct == 100 && last_reported_pct != 100)) {
                printf("    (%3d.00/100%%)\n", pct);
                fflush(stdout);
                last_reported_pct = pct;
            }
        }
    }

    if (bw_flush(&bw, true) != 0) {
        goto cleanup;
    }
    if (dst_fd != STDOUT_FILENO) {
        if (fsync(dst_fd) != 0 && errno != EINVAL && errno != ENOTSUP) {
            fprintf(stderr, "asiwin-qcow2-raw: fsync warning: %s\n", strerror(errno));
        }
    }

    if (show_progress && dst_fd != STDOUT_FILENO) {
        if (last_reported_pct < 100) {
            printf("    (100.00/100%%)\n");
        }
        printf("[asiwin-qcow2-raw] Done: wrote %" PRIu64 " bytes cleanly.\n", bytes_written);
        fflush(stdout);
    }

    ret = 0;

cleanup:
    free(l1_raw);
    free(l2_raw);
    free(cluster_buf);
    free(comp_buf);
    free(io_buf);
    if (dst_fd >= 0 && dst_fd != STDOUT_FILENO) {
        close(dst_fd);
    }
    close(src_fd);
    return ret;
}

static void print_usage(FILE *fp) {
    fprintf(fp,
            "asiwin-qcow2-raw %s — Built-in zero-dependency QCOW2->RAW converter for AsiWin Installer\n"
            "Usage:\n"
            "  asiwin-qcow2-raw convert [-p] [-f qcow2] [-O raw] <source.qcow2> <destination>\n"
            "  asiwin-qcow2-raw info <source.qcow2>\n"
            "  asiwin-qcow2-raw --version\n",
            ASIWIN_QCOW2_VERSION_STR);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        print_usage(stderr);
        return 2;
    }

    if (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-V") == 0) {
        printf("asiwin-qcow2-raw %s (native arm64, system libz)\n", ASIWIN_QCOW2_VERSION_STR);
        return 0;
    }
    if (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0) {
        print_usage(stdout);
        return 0;
    }

    if (strcmp(argv[1], "info") == 0) {
        if (argc != 3) {
            print_usage(stderr);
            return 2;
        }
        return cmd_info(argv[2]);
    }

    if (strcmp(argv[1], "convert") == 0) {
        bool show_progress = false;
        const char *pos[2] = {NULL, NULL};
        int pos_count = 0;

        for (int i = 2; i < argc; i++) {
            const char *a = argv[i];
            if (strcmp(a, "-p") == 0) {
                show_progress = true;
            } else if (strcmp(a, "-f") == 0) {
                if (i + 1 >= argc) {
                    fprintf(stderr, "asiwin-qcow2-raw: -f requires an argument\n");
                    return 2;
                }
                i++;
                if (strcmp(argv[i], "qcow2") != 0) {
                    fprintf(stderr, "asiwin-qcow2-raw: unsupported input format '%s' (expected qcow2)\n", argv[i]);
                    return 2;
                }
            } else if (strcmp(a, "-O") == 0) {
                if (i + 1 >= argc) {
                    fprintf(stderr, "asiwin-qcow2-raw: -O requires an argument\n");
                    return 2;
                }
                i++;
                if (strcmp(argv[i], "raw") != 0) {
                    fprintf(stderr, "asiwin-qcow2-raw: unsupported output format '%s' (expected raw)\n", argv[i]);
                    return 2;
                }
            } else if (a[0] == '-' && a[1] != '\0') {
                fprintf(stderr, "asiwin-qcow2-raw: unknown option '%s'\n", a);
                return 2;
            } else {
                if (pos_count >= 2) {
                    fprintf(stderr, "asiwin-qcow2-raw: too many positional arguments\n");
                    return 2;
                }
                pos[pos_count++] = a;
            }
        }

        if (pos_count != 2) {
            print_usage(stderr);
            return 2;
        }
        return cmd_convert(pos[0], pos[1], show_progress);
    }

    fprintf(stderr, "asiwin-qcow2-raw: unknown subcommand '%s'\n", argv[1]);
    print_usage(stderr);
    return 2;
}
