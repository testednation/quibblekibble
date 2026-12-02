/* Read-only ReFS 3.x (3.4 - 3.14) UEFI filesystem driver for QuibbleKibble.
 * Binds to BlockIo handles carrying a ReFS 3.x VBR, installs
 * EFI_SIMPLE_FILE_SYSTEM_PROTOCOL plus EFI_QUIBBLE_PROTOCOL ("refs").
 *
 * Verified against Windows 11 / Server 2025 ReFS 3.14 volumes. */

#include <efi.h>
#include <efilink.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "misc.h"
#include "quibbleproto.h"

#define UNUSED(x) (void)(x)

static EFI_SYSTEM_TABLE* systable = nullptr;
static EFI_BOOT_SERVICES* bs = nullptr;
static EFI_DRIVER_BINDING_PROTOCOL drvbind;
static EFI_QUIBBLE_INFO_PROTOCOL* info_proto = nullptr;

static void do_print(const char* s) {
    if (info_proto)
        info_proto->Print(s);
}
#define DBG(s) do_print("REFS: " s "\n")

static uint16_t rd16(const uint8_t* p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}
static uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t* p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static UINTN wstrlen(const char16_t* s) {
    UINTN n = 0;
    while (s[n]) n++;
    return n;
}

static char16_t wtolower(char16_t c) {
    if (c >= u'A' && c <= u'Z') return (char16_t)(c + 32);
    return c;
}

static bool weq_ci(const char16_t* a, UINTN alen, const uint8_t* b_utf16le, UINTN blen_bytes) {
    if (alen * 2 != blen_bytes) return false;
    for (UINTN i = 0; i < alen; i++) {
        char16_t bc = (char16_t)rd16(b_utf16le + i * 2);
        if (wtolower(a[i]) != wtolower(bc)) return false;
    }
    return true;
}

/* ---------- data structures ---------- */

struct container_map_entry {
    uint64_t cid;
    uint64_t phys_lcn;
};

struct refs_extent {
    uint64_t file_vcn;      /* cluster offset within file */
    uint64_t target_vcn;    /* virtual cluster in ReFS container space */
    uint64_t cluster_count;
};

struct dir_list_entry {
    char16_t* name;
    bool is_dir;
    uint64_t size;
};

struct volume {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL proto;
    EFI_QUIBBLE_PROTOCOL quibble_proto;
    EFI_HANDLE controller;
    EFI_BLOCK_IO_PROTOCOL* block;
    uint32_t block_size;        /* BlockIo media block size (usually 512) */
    uint32_t bytes_per_sector;  /* ReFS VBR bytes per sector */
    uint32_t sectors_per_cluster;
    uint32_t cluster_size;      /* bytes_per_sector * sectors_per_cluster (4096) */
    uint32_t page_size;         /* 4 * cluster_size (16384) */
    uint64_t total_clusters;
    uint64_t obj_table_vcns[4];
    uint64_t root_dir_vcns[4];
    container_map_entry* containers;
    uint32_t n_containers;
    uint32_t cap_containers;
};

struct inode {
    EFI_FILE_PROTOCOL proto;
    volume* vol;
    bool is_dir;
    uint64_t dir_vcns[4];
    uint64_t size;
    uint64_t position;
    /* Resident file data */
    uint8_t* resident_data;
    uint32_t resident_len;
    /* Non-resident file extents */
    refs_extent* extents;
    uint32_t n_extents;
    uint32_t cap_extents;
    /* Directory enumeration cache */
    dir_list_entry* dir_entries;
    uint32_t n_dir_entries;
    uint32_t dir_index;
    bool dir_loaded;
    char16_t* name;
};

static void* efi_alloc(UINTN sz) {
    void* p = nullptr;
    if (sz == 0) sz = 1;
    if (EFI_ERROR(bs->AllocatePool(EfiBootServicesData, sz, &p)))
        return nullptr;
    return p;
}

static void efi_free(void* p) {
    if (p) bs->FreePool(p);
}

/* ---------- low-level I/O ---------- */

static EFI_STATUS read_clusters_phys(volume& vol, uint64_t phys_lcn, uint32_t count, void* buf) {
    uint64_t byte_off = phys_lcn * (uint64_t)vol.cluster_size;
    uint64_t lba = byte_off / vol.block_size;
    uint64_t nbytes = (uint64_t)count * (uint64_t)vol.cluster_size;
    return vol.block->ReadBlocks(vol.block, vol.block->Media->MediaId, lba, (UINTN)nbytes, buf);
}

static EFI_STATUS read_page4_phys(volume& vol, const uint64_t lcns[4], uint8_t* buf) {
    if (lcns[1] == lcns[0] + 1 && lcns[2] == lcns[0] + 2 && lcns[3] == lcns[0] + 3) {
        return read_clusters_phys(vol, lcns[0], 4, buf);
    }
    for (int i = 0; i < 4; i++) {
        EFI_STATUS st = read_clusters_phys(vol, lcns[i], 1, buf + (UINTN)i * vol.cluster_size);
        if (EFI_ERROR(st)) return st;
    }
    return EFI_SUCCESS;
}

static bool vcn_to_lcn(const volume& vol, uint64_t vcn, uint64_t& out_lcn) {
    uint64_t cid = vcn >> 15;
    if (cid == 0) {
        out_lcn = vcn;
        return true;
    }
    /* Binary search sorted containers */
    uint32_t lo = 0, hi = vol.n_containers;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (vol.containers[mid].cid == cid) {
            out_lcn = vol.containers[mid].phys_lcn + (vcn & 0x7fffULL);
            return true;
        }
        if (vol.containers[mid].cid < cid) lo = mid + 1;
        else hi = mid;
    }
    return false;
}

static EFI_STATUS read_page4_virt(volume& vol, const uint64_t vcns[4], uint8_t* buf) {
    uint64_t lcns[4];
    for (int i = 0; i < 4; i++) {
        if (!vcn_to_lcn(vol, vcns[i], lcns[i]))
            return EFI_VOLUME_CORRUPTED;
    }
    return read_page4_phys(vol, lcns, buf);
}

/* ---------- Container table loader ---------- */

static void add_container(volume& vol, uint64_t cid, uint64_t phys_lcn) {
    if (vol.n_containers >= vol.cap_containers) {
        uint32_t new_cap = vol.cap_containers ? vol.cap_containers * 2 : 256;
        auto* n = (container_map_entry*)efi_alloc(new_cap * sizeof(container_map_entry));
        if (!n) return;
        if (vol.containers) {
            memcpy(n, vol.containers, vol.n_containers * sizeof(container_map_entry));
            efi_free(vol.containers);
        }
        vol.containers = n;
        vol.cap_containers = new_cap;
    }
    /* Insert sorted by cid (container table is already sorted, so usually O(1) append) */
    uint32_t idx = vol.n_containers;
    while (idx > 0 && vol.containers[idx - 1].cid > cid) {
        vol.containers[idx] = vol.containers[idx - 1];
        idx--;
    }
    vol.containers[idx].cid = cid;
    vol.containers[idx].phys_lcn = phys_lcn;
    vol.n_containers++;
}

static EFI_STATUS load_container_table_node(volume& vol, const uint64_t lcns[4], int depth) {
    if (depth > 8) return EFI_VOLUME_CORRUPTED;
    auto* pg = (uint8_t*)efi_alloc(vol.page_size);
    if (!pg) return EFI_OUT_OF_RESOURCES;

    EFI_STATUS st = read_page4_phys(vol, lcns, pg);
    if (EFI_ERROR(st)) { efi_free(pg); return st; }

    if (memcmp(pg, "MSB+", 4) != 0) { efi_free(pg); return EFI_VOLUME_CORRUPTED; }

    uint32_t tbl_hdr_sz = rd32(pg + 0x50);
    uint32_t nh = 0x50 + tbl_hdr_sz;
    if (nh + 0x20 > vol.page_size) { efi_free(pg); return EFI_VOLUME_CORRUPTED; }

    uint8_t height = pg[nh + 0x0c];
    uint32_t row_off_start = nh + rd32(pg + nh + 0x10);
    uint32_t row_count = rd32(pg + nh + 0x14);

    for (uint32_t i = 0; i < row_count; i++) {
        if (row_off_start + (i + 1) * 4 > vol.page_size) break;
        uint32_t r_off = nh + (rd32(pg + row_off_start + i * 4) & 0xffff);
        if (r_off + 16 > vol.page_size) continue;

        uint16_t k_off = rd16(pg + r_off + 4);
        uint16_t k_len = rd16(pg + r_off + 6);
        uint16_t r_flags = rd16(pg + r_off + 8);
        uint16_t v_off = rd16(pg + r_off + 10);
        uint16_t v_len = rd16(pg + r_off + 12);
        if (r_flags & 4) continue;
        if (r_off + v_off + v_len > vol.page_size || r_off + k_off + k_len > vol.page_size) continue;

        const uint8_t* key = pg + r_off + k_off;
        const uint8_t* val = pg + r_off + v_off;

        if (height > 0) {
            if (v_len >= 32) {
                uint64_t child[4] = { rd64(val), rd64(val + 8), rd64(val + 16), rd64(val + 24) };
                load_container_table_node(vol, child, depth + 1);
            }
        } else {
            if (k_len >= 8 && v_len >= 0x98) {
                uint64_t cid = rd64(key);
                uint64_t phys = rd64(val + 0x90);
                add_container(vol, cid, phys);
            }
        }
    }

    efi_free(pg);
    return EFI_SUCCESS;
}

/* ---------- Object Table lookup ---------- */

static bool find_object_node(volume& vol, const uint64_t vcns[4], uint64_t id_hi, uint64_t id_lo,
                             uint64_t out_vcns[4], int depth) {
    if (depth > 8) return false;
    auto* pg = (uint8_t*)efi_alloc(vol.page_size);
    if (!pg) return false;

    if (EFI_ERROR(read_page4_virt(vol, vcns, pg)) || memcmp(pg, "MSB+", 4) != 0) {
        efi_free(pg);
        return false;
    }

    uint32_t nh = 0x50 + rd32(pg + 0x50);
    if (nh + 0x20 > vol.page_size) { efi_free(pg); return false; }

    uint8_t height = pg[nh + 0x0c];
    uint32_t row_off_start = nh + rd32(pg + nh + 0x10);
    uint32_t row_count = rd32(pg + nh + 0x14);

    if (height == 0) {
        for (uint32_t i = 0; i < row_count; i++) {
            if (row_off_start + (i + 1) * 4 > vol.page_size) break;
            uint32_t r_off = nh + (rd32(pg + row_off_start + i * 4) & 0xffff);
            if (r_off + 16 > vol.page_size) continue;
            uint16_t k_off = rd16(pg + r_off + 4), k_len = rd16(pg + r_off + 6);
            uint16_t r_flags = rd16(pg + r_off + 8);
            uint16_t v_off = rd16(pg + r_off + 10), v_len = rd16(pg + r_off + 12);
            if (r_flags & 4) continue;
            if (k_len >= 16 && v_len >= 0x40 && r_off + v_off + v_len <= vol.page_size) {
                const uint8_t* key = pg + r_off + k_off;
                if (rd64(key) == id_hi && rd64(key + 8) == id_lo) {
                    const uint8_t* val = pg + r_off + v_off;
                    for (int k = 0; k < 4; k++) out_vcns[k] = rd64(val + 0x20 + k * 8);
                    efi_free(pg);
                    return true;
                }
            }
        }
        efi_free(pg);
        return false;
    }

    /* Internal node: try lower-bound match first, then upper-bound / fallback scan */
    int chosen = -1;
    for (uint32_t i = 0; i < row_count; i++) {
        if (row_off_start + (i + 1) * 4 > vol.page_size) break;
        uint32_t r_off = nh + (rd32(pg + row_off_start + i * 4) & 0xffff);
        if (r_off + 16 > vol.page_size) continue;
        uint16_t k_off = rd16(pg + r_off + 4), k_len = rd16(pg + r_off + 6);
        uint16_t r_flags = rd16(pg + r_off + 8);
        if (r_flags & 4) continue;
        if (k_len < 16) {
            chosen = (int)i;
        } else {
            const uint8_t* key = pg + r_off + k_off;
            uint64_t khi = rd64(key), klo = rd64(key + 8);
            if (khi < id_hi || (khi == id_hi && klo <= id_lo))
                chosen = (int)i;
            else
                break;
        }
    }

    bool found = false;
    if (chosen >= 0) {
        uint32_t r_off = nh + (rd32(pg + row_off_start + (uint32_t)chosen * 4) & 0xffff);
        uint16_t v_off = rd16(pg + r_off + 10), v_len = rd16(pg + r_off + 12);
        if (v_len >= 32 && r_off + v_off + v_len <= vol.page_size) {
            const uint8_t* val = pg + r_off + v_off;
            uint64_t child[4] = { rd64(val), rd64(val + 8), rd64(val + 16), rd64(val + 24) };
            found = find_object_node(vol, child, id_hi, id_lo, out_vcns, depth + 1);
        }
    }
    if (!found) {
        for (uint32_t i = 0; i < row_count && !found; i++) {
            if ((int)i == chosen) continue;
            if (row_off_start + (i + 1) * 4 > vol.page_size) break;
            uint32_t r_off = nh + (rd32(pg + row_off_start + i * 4) & 0xffff);
            if (r_off + 16 > vol.page_size) continue;
            uint16_t r_flags = rd16(pg + r_off + 8);
            uint16_t v_off = rd16(pg + r_off + 10), v_len = rd16(pg + r_off + 12);
            if (r_flags & 4) continue;
            if (v_len >= 32 && r_off + v_off + v_len <= vol.page_size) {
                const uint8_t* val = pg + r_off + v_off;
                uint64_t child[4] = { rd64(val), rd64(val + 8), rd64(val + 16), rd64(val + 24) };
                found = find_object_node(vol, child, id_hi, id_lo, out_vcns, depth + 1);
            }
        }
    }
    efi_free(pg);
    return found;
}

/* ---------- Extent parsing for non-resident files ---------- */

static void add_extent(inode& ino, uint64_t file_vcn, uint64_t target_vcn, uint64_t count) {
    if (count == 0) return;
    if (ino.n_extents >= ino.cap_extents) {
        uint32_t nc = ino.cap_extents ? ino.cap_extents * 2 : 16;
        auto* e = (refs_extent*)efi_alloc(nc * sizeof(refs_extent));
        if (!e) return;
        if (ino.extents) {
            memcpy(e, ino.extents, ino.n_extents * sizeof(refs_extent));
            efi_free(ino.extents);
        }
        ino.extents = e;
        ino.cap_extents = nc;
    }
    ino.extents[ino.n_extents].file_vcn = file_vcn;
    ino.extents[ino.n_extents].target_vcn = target_vcn;
    ino.extents[ino.n_extents].cluster_count = count;
    ino.n_extents++;
}

static void parse_extents_from_node(volume& vol, const uint8_t* buf, uint32_t buf_len,
                                    uint32_t nh, inode& ino, int depth) {
    if (depth > 8 || nh + 0x20 > buf_len) return;
    uint8_t height = buf[nh + 0x0c];
    uint8_t flags = buf[nh + 0x0d];
    uint32_t row_off_start = nh + rd32(buf + nh + 0x10);
    uint32_t row_count = rd32(buf + nh + 0x14);

    if (height > 0) {
        for (uint32_t i = 0; i < row_count; i++) {
            if (row_off_start + (i + 1) * 4 > buf_len) break;
            uint32_t r_off = nh + (rd32(buf + row_off_start + i * 4) & 0xffff);
            if (r_off + 16 > buf_len) continue;
            uint16_t r_flags = rd16(buf + r_off + 8);
            uint16_t v_off = rd16(buf + r_off + 10), v_len = rd16(buf + r_off + 12);
            if (r_flags & 4) continue;
            if (v_len >= 32 && r_off + v_off + v_len <= buf_len) {
                const uint8_t* val = buf + r_off + v_off;
                uint64_t child[4] = { rd64(val), rd64(val + 8), rd64(val + 16), rd64(val + 24) };
                auto* pg = (uint8_t*)efi_alloc(vol.page_size);
                if (pg) {
                    if (!EFI_ERROR(read_page4_virt(vol, child, pg)) && memcmp(pg, "MSB+", 4) == 0) {
                        uint32_t cnh = 0x50 + rd32(pg + 0x50);
                        parse_extents_from_node(vol, pg, vol.page_size, cnh, ino, depth + 1);
                    }
                    efi_free(pg);
                }
            }
        }
        return;
    }

    /* Leaf node */
    if (flags & 0x08) {
        /* Compact 24-byte extent rows (ReFS 3.x) */
        for (uint32_t i = 0; i < row_count; i++) {
            if (row_off_start + (i + 1) * 4 > buf_len) break;
            uint32_t r_off = nh + (rd32(buf + row_off_start + i * 4) & 0xffff);
            if (r_off + 24 > buf_len) continue;
            uint64_t target_vcn = rd64(buf + r_off + 0x00);
            uint64_t file_vcn = rd64(buf + r_off + 0x0c);
            uint32_t count = rd32(buf + r_off + 0x14);
            add_extent(ino, file_vcn, target_vcn, count);
        }
    } else {
        /* Standard MSB+ key/val extent rows */
        for (uint32_t i = 0; i < row_count; i++) {
            if (row_off_start + (i + 1) * 4 > buf_len) break;
            uint32_t r_off = nh + (rd32(buf + row_off_start + i * 4) & 0xffff);
            if (r_off + 16 > buf_len) continue;
            uint16_t k_off = rd16(buf + r_off + 4), k_len = rd16(buf + r_off + 6);
            uint16_t r_flags = rd16(buf + r_off + 8);
            uint16_t v_off = rd16(buf + r_off + 10), v_len = rd16(buf + r_off + 12);
            if (r_flags & 4) continue;
            if (k_len >= 8 && v_len >= 16 && r_off + v_off + v_len <= buf_len) {
                uint64_t file_vcn = rd64(buf + r_off + k_off);
                uint64_t count = rd64(buf + r_off + v_off);
                uint64_t target_vcn = rd64(buf + r_off + v_off + 8);
                add_extent(ino, file_vcn, target_vcn, count);
            }
        }
    }
}

static void parse_file_record(volume& vol, const uint8_t* rec, uint32_t rec_len, inode& ino) {
    if (rec_len < 0x28) return;
    uint32_t nh = rd32(rec);
    if (nh + 0x20 > rec_len) return;

    uint32_t row_off_start = nh + rd32(rec + nh + 0x10);
    uint32_t row_count = rd32(rec + nh + 0x14);

    for (uint32_t i = 0; i < row_count; i++) {
        if (row_off_start + (i + 1) * 4 > rec_len) break;
        uint32_t r_off = nh + (rd32(rec + row_off_start + i * 4) & 0xffff);
        if (r_off + 16 > rec_len) continue;
        uint16_t k_off = rd16(rec + r_off + 4), k_len = rd16(rec + r_off + 6);
        uint16_t r_flags = rd16(rec + r_off + 8);
        uint16_t v_off = rd16(rec + r_off + 10), v_len = rd16(rec + r_off + 12);
        if (r_flags & 4) continue;
        if (k_len < 12 || r_off + k_off + k_len > rec_len || r_off + v_off + v_len > rec_len) continue;

        const uint8_t* key = rec + r_off + k_off;
        const uint8_t* val = rec + r_off + v_off;
        uint32_t attr_type = rd32(key + 8);

        if (attr_type == 0x80000001) {
            /* Resident $DATA */
            if (v_len >= 0x3c) {
                uint64_t fsz = rd64(val + 0x18);
                uint32_t data_off = rd32(val + 0x08) + rd32(val + 0x0c);
                ino.size = fsz;
                if (data_off <= v_len && fsz <= (uint64_t)(v_len - data_off)) {
                    ino.resident_len = (uint32_t)fsz;
                    ino.resident_data = (uint8_t*)efi_alloc(ino.resident_len);
                    if (ino.resident_data)
                        memcpy(ino.resident_data, val + data_off, ino.resident_len);
                }
            }
        } else if (attr_type == 0x80000002 && v_len >= 0x88) {
            /* Non-resident $DATA stream with embedded extent tree */
            uint32_t enh = rd32(val);
            if (enh >= 0x40 && enh + 0x20 <= v_len) {
                ino.size = rd64(val + 0x38);
                parse_extents_from_node(vol, val, v_len, enh, ino, 0);
            }
        }
    }
}

static uint64_t quick_file_size(const uint8_t* rec, uint32_t rec_len) {
    if (rec_len < 0x28) return 0;
    uint32_t nh = rd32(rec);
    if (nh + 0x20 > rec_len) return 0;
    uint32_t row_off_start = nh + rd32(rec + nh + 0x10);
    uint32_t row_count = rd32(rec + nh + 0x14);
    for (uint32_t i = 0; i < row_count; i++) {
        if (row_off_start + (i + 1) * 4 > rec_len) break;
        uint32_t r_off = nh + (rd32(rec + row_off_start + i * 4) & 0xffff);
        if (r_off + 16 > rec_len) continue;
        uint16_t k_off = rd16(rec + r_off + 4), k_len = rd16(rec + r_off + 6);
        uint16_t r_flags = rd16(rec + r_off + 8);
        uint16_t v_off = rd16(rec + r_off + 10), v_len = rd16(rec + r_off + 12);
        if (r_flags & 4 || k_len < 12) continue;
        if (r_off + v_off + v_len > rec_len) continue;
        uint32_t attr_type = rd32(rec + r_off + k_off + 8);
        const uint8_t* val = rec + r_off + v_off;
        if (attr_type == 0x80000001 && v_len >= 0x20) return rd64(val + 0x18);
        if (attr_type == 0x80000002 && v_len >= 0x88) return rd64(val + 0x38);
    }
    return 0;
}

/* ---------- Hard-linked file record loader (id_hi != 0 -> Table[0] (0, id_lo) -> key 0x80000040 + id_hi) ---------- */

static bool find_hardlink_rec_node(volume& vol, const uint64_t vcns[4], uint64_t file_id_hi, uint64_t file_id_lo,
                                   uint8_t*& out_rec, uint32_t& out_len, int depth) {
    if (depth > 8) return false;
    auto* pg = (uint8_t*)efi_alloc(vol.page_size);
    if (!pg) return false;

    if (EFI_ERROR(read_page4_virt(vol, vcns, pg)) || memcmp(pg, "MSB+", 4) != 0) {
        efi_free(pg);
        return false;
    }

    uint32_t nh = 0x50 + rd32(pg + 0x50);
    if (nh + 0x20 > vol.page_size) { efi_free(pg); return false; }

    uint8_t height = pg[nh + 0x0c];
    uint32_t row_off_start = nh + rd32(pg + nh + 0x10);
    uint32_t row_count = rd32(pg + nh + 0x14);

    for (uint32_t i = 0; i < row_count; i++) {
        if (row_off_start + (i + 1) * 4 > vol.page_size) break;
        uint32_t r_off = nh + (rd32(pg + row_off_start + i * 4) & 0xffff);
        if (r_off + 16 > vol.page_size) continue;
        uint16_t k_off = rd16(pg + r_off + 4), k_len = rd16(pg + r_off + 6);
        uint16_t r_flags = rd16(pg + r_off + 8);
        uint16_t v_off = rd16(pg + r_off + 10), v_len = rd16(pg + r_off + 12);
        if (r_flags & 4) continue;
        if (r_off + k_off + k_len > vol.page_size || r_off + v_off + v_len > vol.page_size) continue;

        const uint8_t* key = pg + r_off + k_off;
        const uint8_t* val = pg + r_off + v_off;

        if (height > 0) {
            if (v_len >= 32) {
                uint64_t child[4] = { rd64(val), rd64(val + 8), rd64(val + 16), rd64(val + 24) };
                if (find_hardlink_rec_node(vol, child, file_id_hi, file_id_lo, out_rec, out_len, depth + 1)) {
                    efi_free(pg);
                    return true;
                }
            }
        } else if (k_len >= 16 && rd32(key) == 0x80000040 && rd64(key + 8) == file_id_hi && v_len > 0) {
            if (k_len >= 24 && rd64(key + 16) != file_id_lo) continue;
            out_rec = (uint8_t*)efi_alloc(v_len);
            if (out_rec) {
                memcpy(out_rec, val, v_len);
                out_len = v_len;
                efi_free(pg);
                return true;
            }
        }
    }
    efi_free(pg);
    return false;
}

static bool load_hardlink_file_record(volume& vol, uint64_t file_id_hi, uint64_t obj_lo, uint8_t*& out_rec, uint32_t& out_len) {
    uint64_t hl_vcns[4];
    if (!find_object_node(vol, vol.obj_table_vcns, 0, obj_lo, hl_vcns, 0))
        return false;
    return find_hardlink_rec_node(vol, hl_vcns, file_id_hi, obj_lo, out_rec, out_len, 0);
}

/* ---------- Directory lookup & listing ---------- */

struct lookup_result {
    bool found;
    bool is_dir;
    uint64_t sub_id_hi;
    uint64_t sub_id_lo;
    uint8_t* file_rec;
    uint32_t file_rec_len;
};

static void lookup_dir_node(volume& vol, const uint64_t vcns[4], const char16_t* name, UINTN nlen,
                            lookup_result& res, int depth) {
    if (res.found || depth > 8) return;
    auto* pg = (uint8_t*)efi_alloc(vol.page_size);
    if (!pg) return;

    if (EFI_ERROR(read_page4_virt(vol, vcns, pg)) || memcmp(pg, "MSB+", 4) != 0) {
        efi_free(pg);
        return;
    }

    uint32_t nh = 0x50 + rd32(pg + 0x50);
    if (nh + 0x20 > vol.page_size) { efi_free(pg); return; }

    uint8_t height = pg[nh + 0x0c];
    uint32_t row_off_start = nh + rd32(pg + nh + 0x10);
    uint32_t row_count = rd32(pg + nh + 0x14);

    for (uint32_t i = 0; i < row_count && !res.found; i++) {
        if (row_off_start + (i + 1) * 4 > vol.page_size) break;
        uint32_t r_off = nh + (rd32(pg + row_off_start + i * 4) & 0xffff);
        if (r_off + 16 > vol.page_size) continue;
        uint16_t k_off = rd16(pg + r_off + 4), k_len = rd16(pg + r_off + 6);
        uint16_t r_flags = rd16(pg + r_off + 8);
        uint16_t v_off = rd16(pg + r_off + 10), v_len = rd16(pg + r_off + 12);
        if (r_flags & 4) continue;
        if (r_off + k_off + k_len > vol.page_size || r_off + v_off + v_len > vol.page_size) continue;

        const uint8_t* key = pg + r_off + k_off;
        const uint8_t* val = pg + r_off + v_off;

        if (height > 0) {
            if (v_len >= 32) {
                uint64_t child[4] = { rd64(val), rd64(val + 8), rd64(val + 16), rd64(val + 24) };
                lookup_dir_node(vol, child, name, nlen, res, depth + 1);
            }
        } else {
            if (k_len >= 4) {
                uint32_t k0 = rd32(key);
                if (k0 == 0x20030 || k0 == 0x10030) {
                    if (weq_ci(name, nlen, key + 4, k_len - 4)) {
                        res.found = true;
                        if (k0 == 0x20030 && v_len >= 16) {
                            res.sub_id_hi = rd64(val);
                            res.sub_id_lo = rd64(val + 8);
                            if (res.sub_id_hi != 0) {
                                /* Hard-linked file record stored in Table[0] under (0, sub_id_lo) with key 0x80000040 + sub_id_hi */
                                res.is_dir = false;
                                if (!load_hardlink_file_record(vol, res.sub_id_hi, res.sub_id_lo, res.file_rec, res.file_rec_len))
                                    res.found = false;
                            } else {
                                res.is_dir = true;
                            }
                        } else if (k0 == 0x10030 && v_len > 0) {
                            res.is_dir = false;
                            res.file_rec = (uint8_t*)efi_alloc(v_len);
                            if (res.file_rec) {
                                memcpy(res.file_rec, val, v_len);
                                res.file_rec_len = v_len;
                            }
                        } else {
                            res.found = false;
                        }
                    }
                }
            }
        }
    }
    efi_free(pg);
}

static void collect_dir_entries(volume& vol, const uint64_t vcns[4], inode& dir,
                                uint32_t& cap, int depth) {
    if (depth > 8) return;
    auto* pg = (uint8_t*)efi_alloc(vol.page_size);
    if (!pg) return;

    if (EFI_ERROR(read_page4_virt(vol, vcns, pg)) || memcmp(pg, "MSB+", 4) != 0) {
        efi_free(pg);
        return;
    }

    uint32_t nh = 0x50 + rd32(pg + 0x50);
    if (nh + 0x20 > vol.page_size) { efi_free(pg); return; }

    uint8_t height = pg[nh + 0x0c];
    uint32_t row_off_start = nh + rd32(pg + nh + 0x10);
    uint32_t row_count = rd32(pg + nh + 0x14);

    for (uint32_t i = 0; i < row_count; i++) {
        if (row_off_start + (i + 1) * 4 > vol.page_size) break;
        uint32_t r_off = nh + (rd32(pg + row_off_start + i * 4) & 0xffff);
        if (r_off + 16 > vol.page_size) continue;
        uint16_t k_off = rd16(pg + r_off + 4), k_len = rd16(pg + r_off + 6);
        uint16_t r_flags = rd16(pg + r_off + 8);
        uint16_t v_off = rd16(pg + r_off + 10), v_len = rd16(pg + r_off + 12);
        if (r_flags & 4) continue;
        if (r_off + k_off + k_len > vol.page_size || r_off + v_off + v_len > vol.page_size) continue;

        const uint8_t* key = pg + r_off + k_off;
        const uint8_t* val = pg + r_off + v_off;

        if (height > 0) {
            if (v_len >= 32) {
                uint64_t child[4] = { rd64(val), rd64(val + 8), rd64(val + 16), rd64(val + 24) };
                collect_dir_entries(vol, child, dir, cap, depth + 1);
            }
        } else if (k_len > 4) {
            uint32_t k0 = rd32(key);
            if (k0 == 0x20030 || k0 == 0x10030) {
                if (dir.n_dir_entries >= cap) {
                    uint32_t nc = cap ? cap * 2 : 32;
                    auto* ne = (dir_list_entry*)efi_alloc(nc * sizeof(dir_list_entry));
                    if (!ne) continue;
                    if (dir.dir_entries) {
                        memcpy(ne, dir.dir_entries, dir.n_dir_entries * sizeof(dir_list_entry));
                        efi_free(dir.dir_entries);
                    }
                    dir.dir_entries = ne;
                    cap = nc;
                }
                UINTN nchars = (k_len - 4) / 2;
                auto* nm = (char16_t*)efi_alloc((nchars + 1) * sizeof(char16_t));
                if (!nm) continue;
                memcpy(nm, key + 4, nchars * 2);
                nm[nchars] = 0;

                dir_list_entry& de = dir.dir_entries[dir.n_dir_entries++];
                de.name = nm;
                de.is_dir = (k0 == 0x20030);
                de.size = de.is_dir ? 0 : quick_file_size(val, v_len);
            }
        }
    }
    efi_free(pg);
}

/* ---------- EFI_FILE_PROTOCOL ---------- */

static inode* make_inode(volume* vol);

static EFI_STATUS EFIAPI file_close(EFI_FILE_HANDLE This) {
    auto* ino = (inode*)This;
    if (ino->resident_data) efi_free(ino->resident_data);
    if (ino->extents) efi_free(ino->extents);
    if (ino->dir_entries) {
        for (uint32_t i = 0; i < ino->n_dir_entries; i++)
            efi_free(ino->dir_entries[i].name);
        efi_free(ino->dir_entries);
    }
    if (ino->name) efi_free(ino->name);
    efi_free(ino);
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI file_open(EFI_FILE_HANDLE This, EFI_FILE_HANDLE* NewHandle,
                                   CHAR16* FileName, UINT64 OpenMode, UINT64 Attributes) {
    UNUSED(Attributes);
    if (OpenMode & (EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE))
        return EFI_WRITE_PROTECTED;

    auto* cur = (inode*)This;
    volume* vol = cur->vol;
    if (!cur->is_dir) return EFI_NOT_FOUND;

    const char16_t* p = (const char16_t*)FileName;
    uint64_t cur_vcns[4];
    if (p[0] == u'\\') {
        memcpy(cur_vcns, vol->root_dir_vcns, sizeof(cur_vcns));
        while (*p == u'\\') p++;
    } else {
        memcpy(cur_vcns, cur->dir_vcns, sizeof(cur_vcns));
    }

    if (*p == 0 || (p[0] == u'.' && p[1] == 0)) {
        inode* ni = make_inode(vol);
        if (!ni) return EFI_OUT_OF_RESOURCES;
        ni->is_dir = true;
        memcpy(ni->dir_vcns, cur_vcns, sizeof(cur_vcns));
        *NewHandle = &ni->proto;
        return EFI_SUCCESS;
    }

    while (*p) {
        const char16_t* start = p;
        while (*p && *p != u'\\') p++;
        UINTN seg_len = (UINTN)(p - start);
        while (*p == u'\\') p++;

        if (seg_len == 0 || (seg_len == 1 && start[0] == u'.'))
            continue;

        lookup_result res;
        memset(&res, 0, sizeof(res));
        lookup_dir_node(*vol, cur_vcns, start, seg_len, res, 0);
        if (!res.found) return EFI_NOT_FOUND;

        if (*p != 0) {
            if (!res.is_dir) {
                if (res.file_rec) efi_free(res.file_rec);
                return EFI_NOT_FOUND;
            }
            if (!find_object_node(*vol, vol->obj_table_vcns, res.sub_id_hi, res.sub_id_lo, cur_vcns, 0))
                return EFI_NOT_FOUND;
        } else {
            inode* ni = make_inode(vol);
            if (!ni) {
                if (res.file_rec) efi_free(res.file_rec);
                return EFI_OUT_OF_RESOURCES;
            }
            ni->name = (char16_t*)efi_alloc((seg_len + 1) * sizeof(char16_t));
            if (ni->name) {
                memcpy(ni->name, start, seg_len * 2);
                ni->name[seg_len] = 0;
            }
            if (res.is_dir) {
                ni->is_dir = true;
                if (!find_object_node(*vol, vol->obj_table_vcns, res.sub_id_hi, res.sub_id_lo, ni->dir_vcns, 0)) {
                    file_close(&ni->proto);
                    return EFI_NOT_FOUND;
                }
            } else {
                ni->is_dir = false;
                if (res.file_rec) {
                    parse_file_record(*vol, res.file_rec, res.file_rec_len, *ni);
                    efi_free(res.file_rec);
                }
            }
            *NewHandle = &ni->proto;
            return EFI_SUCCESS;
        }
    }

    return EFI_NOT_FOUND;
}

static EFI_STATUS EFIAPI file_read(EFI_FILE_HANDLE This, UINTN* BufferSize, VOID* Buffer) {
    auto* ino = (inode*)This;
    volume* vol = ino->vol;

    if (ino->is_dir) {
        if (!ino->dir_loaded) {
            uint32_t cap = 0;
            collect_dir_entries(*vol, ino->dir_vcns, *ino, cap, 0);
            ino->dir_loaded = true;
        }
        if (ino->dir_index >= ino->n_dir_entries) {
            *BufferSize = 0;
            return EFI_SUCCESS;
        }
        const dir_list_entry& de = ino->dir_entries[ino->dir_index];
        UINTN nlen = wstrlen(de.name);
        UINTN needed = offsetof(EFI_FILE_INFO, FileName) + (nlen + 1) * sizeof(char16_t);
        if (*BufferSize < needed) {
            *BufferSize = needed;
            return EFI_BUFFER_TOO_SMALL;
        }
        auto* fi = (EFI_FILE_INFO*)Buffer;
        memset(fi, 0, needed);
        fi->Size = needed;
        fi->FileSize = de.size;
        fi->PhysicalSize = de.size;
        fi->Attribute = de.is_dir ? EFI_FILE_DIRECTORY : 0;
        memcpy(fi->FileName, de.name, (nlen + 1) * sizeof(char16_t));
        *BufferSize = needed;
        ino->dir_index++;
        return EFI_SUCCESS;
    }

    if (ino->position >= ino->size) {
        *BufferSize = 0;
        return EFI_SUCCESS;
    }

    uint64_t avail = ino->size - ino->position;
    uint64_t to_read = *BufferSize;
    if (to_read > avail) to_read = avail;

    if (ino->resident_data) {
        memcpy(Buffer, ino->resident_data + ino->position, (size_t)to_read);
        ino->position += to_read;
        *BufferSize = (UINTN)to_read;
        return EFI_SUCCESS;
    }

    auto* cbuf = (uint8_t*)efi_alloc(vol->cluster_size);
    if (!cbuf) return EFI_OUT_OF_RESOURCES;

    uint8_t* dst = (uint8_t*)Buffer;
    uint64_t done = 0;
    while (done < to_read) {
        uint64_t cur_pos = ino->position + done;
        uint64_t f_vcn = cur_pos / vol->cluster_size;
        uint32_t c_off = (uint32_t)(cur_pos % vol->cluster_size);
        uint32_t chunk = vol->cluster_size - c_off;
        if (chunk > to_read - done) chunk = (uint32_t)(to_read - done);

        /* Find extent covering f_vcn */
        bool mapped = false;
        uint64_t t_vcn = 0;
        for (uint32_t i = 0; i < ino->n_extents; i++) {
            const refs_extent& e = ino->extents[i];
            if (f_vcn >= e.file_vcn && f_vcn < e.file_vcn + e.cluster_count) {
                t_vcn = e.target_vcn + (f_vcn - e.file_vcn);
                mapped = true;
                break;
            }
        }

        if (!mapped) {
            memset(dst + done, 0, chunk);
        } else {
            uint64_t phys_lcn = 0;
            if (!vcn_to_lcn(*vol, t_vcn, phys_lcn)) {
                efi_free(cbuf);
                return EFI_VOLUME_CORRUPTED;
            }
            EFI_STATUS st = read_clusters_phys(*vol, phys_lcn, 1, cbuf);
            if (EFI_ERROR(st)) {
                efi_free(cbuf);
                return st;
            }
            memcpy(dst + done, cbuf + c_off, chunk);
        }
        done += chunk;
    }

    efi_free(cbuf);
    ino->position += done;
    *BufferSize = (UINTN)done;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI file_write(EFI_FILE_HANDLE, UINTN*, VOID*) { return EFI_WRITE_PROTECTED; }
static EFI_STATUS EFIAPI file_delete(EFI_FILE_HANDLE) { return EFI_WARN_DELETE_FAILURE; }
static EFI_STATUS EFIAPI file_flush(EFI_FILE_HANDLE) { return EFI_SUCCESS; }

static EFI_STATUS EFIAPI file_get_position(EFI_FILE_HANDLE This, UINT64* Position) {
    auto* ino = (inode*)This;
    if (ino->is_dir) return EFI_UNSUPPORTED;
    *Position = ino->position;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI file_set_position(EFI_FILE_HANDLE This, UINT64 Position) {
    auto* ino = (inode*)This;
    if (ino->is_dir) {
        if (Position != 0) return EFI_UNSUPPORTED;
        ino->dir_index = 0;
        return EFI_SUCCESS;
    }
    ino->position = (Position == 0xFFFFFFFFFFFFFFFFULL) ? ino->size : Position;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI file_get_info(EFI_FILE_HANDLE This, EFI_GUID* InformationType,
                                       UINTN* BufferSize, VOID* Buffer) {
    auto* ino = (inode*)This;
    EFI_GUID fi_guid = EFI_FILE_INFO_ID;
    EFI_GUID fsi_guid = EFI_FILE_SYSTEM_INFO_ID;

    if (memcmp(InformationType, &fi_guid, sizeof(EFI_GUID)) == 0) {
        const char16_t* nm = ino->name ? ino->name : u"";
        UINTN nlen = wstrlen(nm);
        UINTN needed = offsetof(EFI_FILE_INFO, FileName) + (nlen + 1) * sizeof(char16_t);
        if (*BufferSize < needed) {
            *BufferSize = needed;
            return EFI_BUFFER_TOO_SMALL;
        }
        auto* fi = (EFI_FILE_INFO*)Buffer;
        memset(fi, 0, needed);
        fi->Size = needed;
        fi->FileSize = ino->size;
        fi->PhysicalSize = ino->size;
        fi->Attribute = ino->is_dir ? EFI_FILE_DIRECTORY : 0;
        memcpy(fi->FileName, nm, (nlen + 1) * sizeof(char16_t));
        *BufferSize = needed;
        return EFI_SUCCESS;
    }

    if (memcmp(InformationType, &fsi_guid, sizeof(EFI_GUID)) == 0) {
        static const char16_t lbl[] = u"ReFS";
        UINTN needed = offsetof(EFI_FILE_SYSTEM_INFO, VolumeLabel) + sizeof(lbl);
        if (*BufferSize < needed) {
            *BufferSize = needed;
            return EFI_BUFFER_TOO_SMALL;
        }
        auto* fsi = (EFI_FILE_SYSTEM_INFO*)Buffer;
        memset(fsi, 0, needed);
        fsi->Size = needed;
        fsi->ReadOnly = TRUE;
        fsi->VolumeSize = ino->vol->total_clusters * ino->vol->cluster_size;
        fsi->BlockSize = ino->vol->cluster_size;
        memcpy(fsi->VolumeLabel, lbl, sizeof(lbl));
        *BufferSize = needed;
        return EFI_SUCCESS;
    }

    return EFI_UNSUPPORTED;
}

static EFI_STATUS EFIAPI file_set_info(EFI_FILE_HANDLE, EFI_GUID*, UINTN, VOID*) {
    return EFI_WRITE_PROTECTED;
}

static inode* make_inode(volume* vol) {
    auto* ino = (inode*)efi_alloc(sizeof(inode));
    if (!ino) return nullptr;
    memset(ino, 0, sizeof(inode));
    ino->vol = vol;
    ino->proto.Revision = EFI_FILE_PROTOCOL_REVISION;
    ino->proto.Open = file_open;
    ino->proto.Close = file_close;
    ino->proto.Delete = file_delete;
    ino->proto.Read = file_read;
    ino->proto.Write = file_write;
    ino->proto.GetPosition = file_get_position;
    ino->proto.SetPosition = file_set_position;
    ino->proto.GetInfo = file_get_info;
    ino->proto.SetInfo = file_set_info;
    ino->proto.Flush = file_flush;
    return ino;
}

static EFI_STATUS EFIAPI open_volume(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL* This, EFI_FILE_HANDLE* Root) {
    auto* vol = (volume*)This;
    inode* root = make_inode(vol);
    if (!root) return EFI_OUT_OF_RESOURCES;
    root->is_dir = true;
    memcpy(root->dir_vcns, vol->root_dir_vcns, sizeof(root->dir_vcns));
    *Root = &root->proto;
    return EFI_SUCCESS;
}

/* ---------- Volume probing ---------- */

static bool has_refs_signature(EFI_BLOCK_IO_PROTOCOL* block) {
    if (!block || !block->Media || !block->Media->MediaPresent) return false;
    if (!block->Media->LogicalPartition) return false;
    uint32_t bs_sz = block->Media->BlockSize;
    if (bs_sz < 512 || bs_sz > 4096) return false;
    if (block->Media->LastBlock < 256) return false;

    auto* buf = (uint8_t*)efi_alloc(bs_sz);
    if (!buf) return false;
    EFI_STATUS st = block->ReadBlocks(block, block->Media->MediaId, 0, bs_sz, buf);
    bool ok = false;
    if (!EFI_ERROR(st)) {
        if (memcmp(buf + 3, "ReFS\0\0\0\0", 8) == 0 && buf[0x28] == 3)
            ok = true;
    }
    efi_free(buf);
    return ok;
}

static EFI_STATUS probe_volume(volume& vol) {
    auto* vbr = (uint8_t*)efi_alloc(vol.block_size);
    if (!vbr) return EFI_OUT_OF_RESOURCES;

    EFI_STATUS st = vol.block->ReadBlocks(vol.block, vol.block->Media->MediaId, 0, vol.block_size, vbr);
    if (EFI_ERROR(st)) { efi_free(vbr); return st; }

    if (memcmp(vbr + 3, "ReFS\0\0\0\0", 8) != 0 || vbr[0x28] != 3) {
        efi_free(vbr);
        return EFI_UNSUPPORTED;
    }

    uint64_t num_sectors = rd64(vbr + 0x18);
    vol.bytes_per_sector = rd32(vbr + 0x20);
    vol.sectors_per_cluster = rd32(vbr + 0x24);
    efi_free(vbr);

    if (vol.bytes_per_sector < 512 || vol.sectors_per_cluster == 0)
        return EFI_VOLUME_CORRUPTED;

    vol.cluster_size = vol.bytes_per_sector * vol.sectors_per_cluster;
    vol.page_size = vol.cluster_size * 4;
    vol.total_clusters = num_sectors / vol.sectors_per_cluster;

    /* Read Superblock at cluster 0x1E */
    auto* supb = (uint8_t*)efi_alloc(vol.cluster_size);
    if (!supb) return EFI_OUT_OF_RESOURCES;
    st = read_clusters_phys(vol, 0x1e, 1, supb);
    if (EFI_ERROR(st) || memcmp(supb, "SUPB", 4) != 0) {
        efi_free(supb);
        return EFI_VOLUME_CORRUPTED;
    }

    uint32_t c_arr_off = rd32(supb + 0x70);
    uint32_t c_cnt = rd32(supb + 0x74);
    if (c_cnt == 0 || c_arr_off + 8 > vol.cluster_size) {
        efi_free(supb);
        return EFI_VOLUME_CORRUPTED;
    }
    uint64_t chkp_lcn[2] = { rd64(supb + c_arr_off), (c_cnt >= 2) ? rd64(supb + c_arr_off + 8) : 0 };
    efi_free(supb);

    /* Read checkpoints and select highest virtual clock */
    auto* c0 = (uint8_t*)efi_alloc(vol.cluster_size);
    auto* c1 = (uint8_t*)efi_alloc(vol.cluster_size);
    if (!c0 || !c1) { efi_free(c0); efi_free(c1); return EFI_OUT_OF_RESOURCES; }

    bool ok0 = !EFI_ERROR(read_clusters_phys(vol, chkp_lcn[0], 1, c0)) && memcmp(c0, "CHKP", 4) == 0;
    bool ok1 = (c_cnt >= 2) && !EFI_ERROR(read_clusters_phys(vol, chkp_lcn[1], 1, c1)) && memcmp(c1, "CHKP", 4) == 0;
    if (!ok0 && !ok1) { efi_free(c0); efi_free(c1); return EFI_VOLUME_CORRUPTED; }

    const uint8_t* chkp = (ok0 && (!ok1 || rd64(c0 + 0x60) >= rd64(c1 + 0x60))) ? c0 : c1;
    uint32_t tbl_cnt = rd32(chkp + 0x90);
    uint32_t arr_off = rd32(chkp + 0x94);
    if (tbl_cnt < 8 || arr_off + tbl_cnt * 4 > vol.cluster_size) {
        efi_free(c0); efi_free(c1);
        return EFI_VOLUME_CORRUPTED;
    }

    /* Table[0] = Object Table, Table[7] = Container Table */
    uint32_t t0_off = rd32(chkp + arr_off + 0 * 4);
    uint32_t t7_off = rd32(chkp + arr_off + 7 * 4);
    if (t0_off + 32 > vol.cluster_size || t7_off + 32 > vol.cluster_size) {
        efi_free(c0); efi_free(c1);
        return EFI_VOLUME_CORRUPTED;
    }

    uint64_t cont_lcns[4];
    for (int i = 0; i < 4; i++) {
        vol.obj_table_vcns[i] = rd64(chkp + t0_off + i * 8);
        cont_lcns[i] = rd64(chkp + t7_off + i * 8);
    }
    efi_free(c0);
    efi_free(c1);

    /* Load Container Table */
    st = load_container_table_node(vol, cont_lcns, 0);
    if (EFI_ERROR(st) || vol.n_containers == 0) {
        DBG("failed to load container table");
        return EFI_VOLUME_CORRUPTED;
    }

    /* Look up Root Directory (0:600) in Object Table */
    if (!find_object_node(vol, vol.obj_table_vcns, 0, 0x600, vol.root_dir_vcns, 0)) {
        DBG("root directory 0:600 not found");
        return EFI_VOLUME_CORRUPTED;
    }

    DBG("volume probed OK");
    return EFI_SUCCESS;
}

/* ---------- EFI_QUIBBLE_PROTOCOL & Driver Binding ---------- */

static EFI_STATUS EFIAPI get_arc_name(EFI_QUIBBLE_PROTOCOL* This, char* ArcName, UINTN* ArcNameLen) {
    UNUSED(This); UNUSED(ArcName); UNUSED(ArcNameLen);
    return EFI_UNSUPPORTED; /* Use standard GPT multi(0)disk(0)rdisk(0)partition(N) */
}

static EFI_STATUS EFIAPI get_driver_name(EFI_QUIBBLE_PROTOCOL* This, CHAR16* DriverName, UINTN* DriverNameLen) {
    static const char16_t name[] = u"refs";
    UNUSED(This);
    if (*DriverNameLen < sizeof(name)) {
        *DriverNameLen = sizeof(name);
        return EFI_BUFFER_TOO_SMALL;
    }
    *DriverNameLen = sizeof(name);
    memcpy(DriverName, name, sizeof(name));
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI drv_supported(EFI_DRIVER_BINDING_PROTOCOL* This, EFI_HANDLE ControllerHandle,
                                       EFI_DEVICE_PATH_PROTOCOL* RemainingDevicePath) {
    EFI_GUID block_guid = EFI_BLOCK_IO_PROTOCOL_GUID;
    EFI_GUID fs_guid = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
    void* dummy = nullptr;
    EFI_BLOCK_IO_PROTOCOL* block = nullptr;
    UNUSED(RemainingDevicePath);

    if (!EFI_ERROR(bs->HandleProtocol(ControllerHandle, &fs_guid, &dummy)))
        return EFI_ALREADY_STARTED;

    EFI_STATUS st = bs->OpenProtocol(ControllerHandle, &block_guid, (void**)&block,
                                     This->DriverBindingHandle, ControllerHandle,
                                     EFI_OPEN_PROTOCOL_GET_PROTOCOL);
    if (EFI_ERROR(st)) return st;

    bool ok = has_refs_signature(block);
    bs->CloseProtocol(ControllerHandle, &block_guid, This->DriverBindingHandle, ControllerHandle);
    return ok ? EFI_SUCCESS : EFI_UNSUPPORTED;
}

static EFI_STATUS EFIAPI drv_start(EFI_DRIVER_BINDING_PROTOCOL* This, EFI_HANDLE ControllerHandle,
                                   EFI_DEVICE_PATH_PROTOCOL* RemainingDevicePath) {
    EFI_GUID block_guid = EFI_BLOCK_IO_PROTOCOL_GUID;
    EFI_GUID fs_guid = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
    EFI_GUID quibble_guid = EFI_QUIBBLE_PROTOCOL_GUID;
    EFI_BLOCK_IO_PROTOCOL* block = nullptr;
    UNUSED(RemainingDevicePath);

    EFI_STATUS st = bs->OpenProtocol(ControllerHandle, &block_guid, (void**)&block,
                                     This->DriverBindingHandle, ControllerHandle,
                                     EFI_OPEN_PROTOCOL_GET_PROTOCOL);
    if (EFI_ERROR(st)) return st;

    auto* vol = (volume*)efi_alloc(sizeof(volume));
    if (!vol) {
        bs->CloseProtocol(ControllerHandle, &block_guid, This->DriverBindingHandle, ControllerHandle);
        return EFI_OUT_OF_RESOURCES;
    }
    memset(vol, 0, sizeof(volume));
    vol->controller = ControllerHandle;
    vol->block = block;
    vol->block_size = block->Media->BlockSize;

    st = probe_volume(*vol);
    if (EFI_ERROR(st)) {
        if (vol->containers) efi_free(vol->containers);
        efi_free(vol);
        bs->CloseProtocol(ControllerHandle, &block_guid, This->DriverBindingHandle, ControllerHandle);
        return st;
    }

    vol->proto.Revision = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_REVISION;
    vol->proto.OpenVolume = open_volume;
    vol->quibble_proto.GetArcName = get_arc_name;
    vol->quibble_proto.GetWindowsDriverName = get_driver_name;

    st = bs->InstallMultipleProtocolInterfaces(&ControllerHandle, &fs_guid, &vol->proto,
                                                &quibble_guid, &vol->quibble_proto, nullptr);
    if (EFI_ERROR(st)) {
        if (vol->containers) efi_free(vol->containers);
        efi_free(vol);
        bs->CloseProtocol(ControllerHandle, &block_guid, This->DriverBindingHandle, ControllerHandle);
        return st;
    }

    DBG("installed ReFS filesystem protocol");
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI drv_stop(EFI_DRIVER_BINDING_PROTOCOL*, EFI_HANDLE, UINTN, EFI_HANDLE*) {
    return EFI_UNSUPPORTED;
}

static void get_info_protocol(EFI_HANDLE image_handle) {
    EFI_GUID guid = EFI_QUIBBLE_INFO_PROTOCOL_GUID;
    EFI_HANDLE* handles = nullptr;
    UINTN count = 0;
    if (EFI_ERROR(bs->LocateHandleBuffer(ByProtocol, &guid, nullptr, &count, &handles)))
        return;
    for (UINTN i = 0; i < count; i++) {
        if (!EFI_ERROR(bs->OpenProtocol(handles[i], &guid, (void**)&info_proto,
                                        image_handle, nullptr, EFI_OPEN_PROTOCOL_BY_HANDLE_PROTOCOL)))
            break;
    }
    bs->FreePool(handles);
}

extern "C"
EFI_STATUS EFIAPI efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE* SystemTable) {
    EFI_GUID guid = EFI_DRIVER_BINDING_PROTOCOL_GUID;
    systable = SystemTable;
    bs = SystemTable->BootServices;
    get_info_protocol(ImageHandle);
    DBG("driver loaded");

    drvbind.Supported = drv_supported;
    drvbind.Start = drv_start;
    drvbind.Stop = drv_stop;
    drvbind.Version = 0x10;
    drvbind.ImageHandle = ImageHandle;
    drvbind.DriverBindingHandle = ImageHandle;

    EFI_STATUS st = bs->InstallProtocolInterface(&drvbind.DriverBindingHandle, &guid,
                                                 EFI_NATIVE_INTERFACE, &drvbind);
    if (EFI_ERROR(st)) return st;

    /* Proactively bind to any existing ReFS BlockIo partitions */
    EFI_GUID block_guid = EFI_BLOCK_IO_PROTOCOL_GUID;
    EFI_HANDLE* hs = nullptr;
    UINTN n = 0;
    if (!EFI_ERROR(bs->LocateHandleBuffer(ByProtocol, &block_guid, nullptr, &n, &hs))) {
        for (UINTN i = 0; i < n; i++) {
            if (!EFI_ERROR(drv_supported(&drvbind, hs[i], nullptr)))
                drv_start(&drvbind, hs[i], nullptr);
        }
        bs->FreePool(hs);
    }
    return EFI_SUCCESS;
}
