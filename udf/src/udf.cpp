/* Minimal read-only UDF filesystem driver for QuibbleKeeper.
 * Binds to BlockIo, recognises NSR02/NSR03 UDF volumes, installs
 * EFI_SIMPLE_FILE_SYSTEM_PROTOCOL plus the Quibble protocol.
 *
 * Structures and offsets verified against bootchain-29706.iso.
 * Modelled on Mark Harmstone's ntfs-efi driver binding model. */

#include <efi.h>
#include <efilink.h>
#include <stddef.h>
#include <string.h>
#include "udf.h"
#include "quibbleproto.h"

#define UNUSED(x) (void)(x)

#include <new>

static UINTN udf_strlen(const char16_t* s) {
    UINTN n = 0;
    while (s[n]) n++;
    return n;
}

struct extent {
    uint32_t lba;       /* partition-relative */
    uint32_t length;    /* bytes */
};

struct volume {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL proto;
    EFI_QUIBBLE_PROTOCOL quibble_proto;
    EFI_HANDLE controller;
    EFI_BLOCK_IO_PROTOCOL* block;
    EFI_DISK_IO_PROTOCOL* disk_io;
    uint32_t lbs;           /* logical block size (bytes) */
    uint32_t part_start;    /* absolute sector of partition start */
    uint32_t root_icb_lba;  /* partition-relative LBA of root FE */
    uint32_t vol_id[4];     /* stable 128-bit id derived from volume geometry */
};

struct inode {
    inode(volume& v) : vol(v) { }
    ~inode();
    EFI_FILE_PROTOCOL proto;
    volume& vol;
    uint32_t icb_lba;
    uint8_t file_type;      /* UDF_FT_DIR / UDF_FT_FILE */
    uint64_t size;
    uint64_t position;
    bool loaded;
    extent* extents;
    unsigned int n_extents;
    uint8_t* dir_data;      /* cached directory bytes */
    uint32_t dir_len;
    char16_t* name;         /* basename, for GetInfo */
};

static EFI_SYSTEM_TABLE* systable;
static EFI_BOOT_SERVICES* bs;
static EFI_DRIVER_BINDING_PROTOCOL drvbind;
static EFI_QUIBBLE_INFO_PROTOCOL* info_proto = nullptr;

static uint32_t vol_lbs(volume& v) { return v.lbs; }
static EFI_STATUS vol_read_sectors(volume& v, uint32_t sec, uint64_t n, void* buf);

static void do_print(const char* s) {
    if (info_proto)
        info_proto->Print(s);
}
#define DBG(s) do_print("UDFDBG: " s "\n")

/* ---------- low-level reads ---------- */

/* Read nbytes at absolute sector sec (may span sectors). */
static EFI_STATUS read_sectors(volume& vol, uint32_t sec, uint64_t nbytes, void* buf) {
    EFI_STATUS st;
    uint8_t* p = (uint8_t*)buf;
    uint64_t done = 0;
    while (done < nbytes) {
        uint64_t chunk = nbytes - done;
        if (chunk > vol.lbs) chunk = vol.lbs;
        st = vol.block->ReadBlocks(vol.block, vol.block->Media->MediaId,
                                   sec + (uint32_t)(done / vol.lbs),
                                   (UINTN)chunk, p + done);
        if (EFI_ERROR(st)) return st;
        done += chunk;
    }
    return EFI_SUCCESS;
}

/* Read a logical block at partition-relative LBA. */
static EFI_STATUS read_lba(volume& vol, uint32_t lba, void* buf) {
    return vol.block->ReadBlocks(vol.block, vol.block->Media->MediaId,
                                 vol.part_start + lba, vol.lbs, buf);
}

/* ---------- volume recognition ---------- */

/* Check sectors 16..31 for BEA01 + NSR02/NSR03 + TEA01. */
static bool has_udf_signature(EFI_BLOCK_IO_PROTOCOL* block) {
    if (!block || !block->Media || !block->Media->MediaPresent) return false;
    if (block->Media->LastBlock < 256) return false;
    uint32_t lbs = block->Media->BlockSize;
    if (lbs < 512 || lbs > 4096) return false;

    uint8_t* buf = nullptr;
    EFI_STATUS st = bs->AllocatePool(EfiBootServicesData, lbs, (void**)&buf);
    if (EFI_ERROR(st) || !buf) return false;

    bool bea = false, nsr = false;
    for (uint32_t s = 16; s < 32; s++) {
        st = block->ReadBlocks(block, block->Media->MediaId, s, lbs, buf);
        if (EFI_ERROR(st)) {
            bs->FreePool(buf);
            return false;
        }
        if (buf[0] == 0 && memcmp(buf + 1, "BEA01", 5) == 0) bea = true;
        if (buf[0] == 0 && (memcmp(buf + 1, "NSR02", 5) == 0 ||
                            memcmp(buf + 1, "NSR03", 5) == 0)) nsr = true;
    }
    bs->FreePool(buf);
    return bea && nsr;
}

static bool valid_tag(const udf_tag* t, uint16_t id) {
    return t->id == id && t->version >= 2;
}

/* Locate UDF geometry: LBS, partition start, root ICB LBA. */
static EFI_STATUS probe_volume(volume& vol) {
    EFI_STATUS st;
    uint8_t* buf = nullptr;
    udf_avdp* avdp;
    udf_lvd* lvd;
    udf_pds* pds;
    udf_fsd* fsd;
    uint32_t vds, lvd_sec = 0;
    bool found_lvd = false, found_pds = false;
    lvd = nullptr; pds = nullptr; fsd = nullptr;

    st = bs->AllocatePool(EfiBootServicesData, vol.lbs, (void**)&buf);
    if (EFI_ERROR(st)) return st;

    /* Anchor at sector 256 (UDF 2.1.6 requires it). */
    st = vol.block->ReadBlocks(vol.block, vol.block->Media->MediaId,
                               UDF_AVDP_SECTOR, vol.lbs, buf);
    if (EFI_ERROR(st)) goto out;
    avdp = (udf_avdp*)buf;
    if (!valid_tag(&avdp->tag, UDF_TAG_AVDP)) { st = EFI_UNSUPPORTED; goto out; }
    vds = avdp->main_vds.location;

    /* Walk the volume descriptor sequence. */
    for (uint32_t s = vds; s < vds + 64; s++) {
        udf_tag* t;
        st = vol.block->ReadBlocks(vol.block, vol.block->Media->MediaId, s, vol.lbs, buf);
        if (EFI_ERROR(st)) goto out;
        t = (udf_tag*)buf;
        if (t->id == UDF_TAG_TERM || t->id == 0) break;

        if (t->id == UDF_TAG_LVD && !found_lvd) {
            lvd = (udf_lvd*)buf;
            vol.lbs = lvd->lbs;
            if (vol.lbs < 512 || vol.lbs > 65536) { st = EFI_UNSUPPORTED; goto out; }
            lvd_sec = s;
            found_lvd = true;
        } else if (t->id == UDF_TAG_PDS && !found_pds) {
            pds = (udf_pds*)buf;
            vol.part_start = pds->start;
            found_pds = true;
        }
    }
    if (!found_lvd || !found_pds) { st = EFI_UNSUPPORTED; goto out; }

    /* Re-read descriptors now that we know the true LBS. */
    st = bs->FreePool(buf);
    st = bs->AllocatePool(EfiBootServicesData, vol.lbs, (void**)&buf);
    if (EFI_ERROR(st)) return st;

    st = vol.block->ReadBlocks(vol.block, vol.block->Media->MediaId, lvd_sec, vol.lbs, buf);
    if (EFI_ERROR(st)) goto out;
    lvd = (udf_lvd*)buf;
    if (!valid_tag(&lvd->tag, UDF_TAG_LVD)) { st = EFI_UNSUPPORTED; goto out; }

    /* FSD is at partition-relative LBA of the LVD's long_ad. */
    {
        uint32_t fsd_lba = lvd->fsd.location;
        st = read_lba(vol, fsd_lba, buf);
        if (EFI_ERROR(st)) goto out;
        fsd = (udf_fsd*)buf;
        if (!valid_tag(&fsd->tag, UDF_TAG_FSD)) { st = EFI_UNSUPPORTED; goto out; }
        vol.root_icb_lba = fsd->root_icb.location;
    }

    /* Derive a stable 128-bit volume id from geometry + descriptor serials. */
    vol.vol_id[0] = vol.part_start ^ (vol.lbs << 16);
    vol.vol_id[1] = vol.root_icb_lba;
    vol.vol_id[2] = ((uint32_t)lvd->tag.serial << 16) | fsd->tag.serial;
    vol.vol_id[3] = 0x55444600u | UDF_TAG_FSD; /* "UDF" marker */

out:
    if (buf) bs->FreePool(buf);
    return st;
}

/* ---------- inode loading ---------- */

static EFI_STATUS load_inode(inode& ino) {
    EFI_STATUS st;
    uint8_t* buf = nullptr;
    udf_tag* t;
    udf_fe* fe;
    uint32_t ad_type, l_ea, l_ad, ad_off, n, i;
    uint8_t* ad;

    st = bs->AllocatePool(EfiBootServicesData, vol_lbs(ino.vol), (void**)&buf);
    if (EFI_ERROR(st)) return st;

    st = read_lba(ino.vol, ino.icb_lba, buf);
    if (EFI_ERROR(st)) goto out;
    t = (udf_tag*)buf;

    if (t->id == UDF_TAG_FE) {
        fe = (udf_fe*)buf;
        ino.file_type = fe->icb.file_type;
        ino.size = fe->info_len;
        ad_type = fe->icb.flags & 7;
        l_ea = fe->l_ea;
        l_ad = fe->l_ad;
        ad_off = 176 + l_ea;
    } else if (t->id == UDF_TAG_EFE) {
        udf_efe* efe = (udf_efe*)buf;
        ino.file_type = efe->icb.file_type;
        ino.size = efe->info_len;
        ad_type = efe->icb.flags & 7;
        l_ea = efe->l_ea;
        l_ad = efe->l_ad;
        ad_off = 216 + l_ea;
    } else {
        st = EFI_UNSUPPORTED;
        goto out;
    }

    ad = buf + ad_off;

    if (ad_type == UDF_AD_INLINE) {
        /* Data stored inline in the AD area. */
        n = 1;
        st = bs->AllocatePool(EfiBootServicesData, sizeof(extent), (void**)&ino.extents);
        if (EFI_ERROR(st)) goto out;
        /* Inline data: encode as a special extent with lba=0 and store pointer. */
        ino.extents[0].lba = 0;
        ino.extents[0].length = l_ad;
        /* Copy inline data into dir_data for directories. */
        if (ino.file_type == UDF_FT_DIR) {
            st = bs->AllocatePool(EfiBootServicesData, l_ad, (void**)&ino.dir_data);
            if (EFI_ERROR(st)) goto out;
            memcpy(ino.dir_data, ad, l_ad);
            ino.dir_len = l_ad;
        }
    } else if (ad_type == UDF_AD_SHORT) {
        n = l_ad / 8;
        if (n == 0) { st = EFI_UNSUPPORTED; goto out; }
        st = bs->AllocatePool(EfiBootServicesData, n * sizeof(extent), (void**)&ino.extents);
        if (EFI_ERROR(st)) goto out;
        memset(ino.extents, 0, n * sizeof(extent));
        for (i = 0; i < n; i++) {
            uint32_t raw = *(uint32_t*)(ad + i * 8);
            ino.extents[i].length = raw & 0x3fffffff;
            ino.extents[i].lba = *(uint32_t*)(ad + i * 8 + 4);
        }
    } else if (ad_type == UDF_AD_LONG) {
        n = l_ad / 16;
        if (n == 0) { st = EFI_UNSUPPORTED; goto out; }
        st = bs->AllocatePool(EfiBootServicesData, n * sizeof(extent), (void**)&ino.extents);
        if (EFI_ERROR(st)) goto out;
        memset(ino.extents, 0, n * sizeof(extent));
        for (i = 0; i < n; i++) {
            uint32_t raw = *(uint32_t*)(ad + i * 16);
            ino.extents[i].length = raw & 0x3fffffff;
            ino.extents[i].lba = *(uint32_t*)(ad + i * 16 + 4);
        }
    } else {
        st = EFI_UNSUPPORTED;
        goto out;
    }
    ino.n_extents = n;
    ino.loaded = true;
    st = EFI_SUCCESS;

out:
    if (buf) bs->FreePool(buf);
    return st;
}

/* ---------- file reads ---------- */

/* Read `size` bytes at logical offset `off` from the file's extents. */
static EFI_STATUS read_extents(inode& ino, uint64_t off, uint64_t size, void* buf) {
    uint8_t* out = (uint8_t*)buf;
    uint64_t done = 0;

    if (ino.n_extents == 0 || !ino.extents) return EFI_INVALID_PARAMETER;

    /* Inline data case: data cached in dir_data. */
    if (ino.extents[0].lba == 0 && ino.extents[0].length == ino.size &&
        ino.dir_data && ino.file_type == UDF_FT_DIR) {
        if (off + size > ino.dir_len) size = ino.dir_len > off ? ino.dir_len - off : 0;
        if (size) memcpy(out, ino.dir_data + off, (UINTN)size);
        return EFI_SUCCESS;
    }

    while (done < size) {
        uint64_t pos = off + done;
        uint64_t acc = 0;
        unsigned int i;
        for (i = 0; i < ino.n_extents; i++) {
            if (pos < acc + ino.extents[i].length) break;
            acc += ino.extents[i].length;
        }
        if (i >= ino.n_extents) break; /* EOF */

        extent& ex = ino.extents[i];
        uint64_t in_ext = pos - acc;
        uint64_t avail = ex.length - in_ext;
        uint64_t chunk = size - done;
        if (chunk > avail) chunk = avail;

        /* Map byte offset within extent to blocks. */
        uint64_t block_off = in_ext / ino.vol.lbs;
        uint64_t byte_in_block = in_ext % ino.vol.lbs;
        uint32_t abs_sec = ino.vol.part_start + ex.lba + (uint32_t)block_off;

        uint64_t need = byte_in_block + chunk;
        uint64_t nblocks = (need + ino.vol.lbs - 1) / ino.vol.lbs;
        uint8_t* tmp = nullptr;
        EFI_STATUS st_alloc = bs->AllocatePool(EfiBootServicesData,
                                              (UINTN)(nblocks * ino.vol.lbs), (void**)&tmp);
        if (EFI_ERROR(st_alloc) || !tmp) return EFI_OUT_OF_RESOURCES;
        EFI_STATUS st = vol_read_sectors(ino.vol, abs_sec, nblocks * ino.vol.lbs, tmp);
        if (EFI_ERROR(st)) { bs->FreePool(tmp); return st; }
        memcpy(out + done, tmp + byte_in_block, (UINTN)chunk);
        bs->FreePool(tmp);

        done += chunk;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS vol_read_sectors(volume& v, uint32_t sec, uint64_t n, void* buf) {
    return read_sectors(v, sec, n, buf);
}

/* ---------- directory parsing ---------- */

/* Convert UDF CS0 dstring to CHAR16 basename. */
static void dstring_to_name(const uint8_t* p, uint8_t l_fi, char16_t* out, UINTN out_len) {
    if (l_fi == 0 || out_len == 0) {
        if (out_len > 0) out[0] = 0;
        return;
    }
    uint8_t comp = p[0];
    UINTN chars = 0;
    if (comp == 16) {
        chars = (l_fi - 1) / 2;
        if (chars > out_len - 1) chars = out_len - 1;
        for (UINTN i = 0; i < chars; i++)
            out[i] = ((uint16_t)p[1 + i * 2] << 8) | (uint16_t)p[2 + i * 2];
    } else {
        chars = l_fi - 1;
        if (chars > out_len - 1) chars = out_len - 1;
        for (UINTN i = 0; i < chars; i++)
            out[i] = p[1 + i];
    }
    out[chars] = 0;
}

/* Read entire directory data into a buffer. */
static EFI_STATUS load_dir_data(inode& ino) {
    if (ino.dir_data) return EFI_SUCCESS;
    if (!ino.loaded) {
        EFI_STATUS st = load_inode(ino);
        if (EFI_ERROR(st)) return st;
    }
    uint32_t len = (uint32_t)ino.size;
    if (len == 0) { ino.dir_data = nullptr; ino.dir_len = 0; return EFI_SUCCESS; }
    EFI_STATUS st = bs->AllocatePool(EfiBootServicesData, len, (void**)&ino.dir_data);
    if (EFI_ERROR(st) || !ino.dir_data) return EFI_OUT_OF_RESOURCES;
    st = read_extents(ino, 0, len, ino.dir_data);
    if (EFI_ERROR(st)) { bs->FreePool(ino.dir_data); ino.dir_data = nullptr; return st; }
    ino.dir_len = len;
    return EFI_SUCCESS;
}

/* Find a FID by name in a directory; return its ICB LBA. */
static EFI_STATUS find_in_dir(inode& dir, const char16_t* name, uint32_t* icb_lba, uint8_t* is_dir) {
    EFI_STATUS st = load_dir_data(dir);
    if (EFI_ERROR(st)) return st;

    uint32_t off = 0;
    char16_t fname[256];
    while (off + 38 <= dir.dir_len) {
        udf_fid* fid = (udf_fid*)(dir.dir_data + off);
        if (!valid_tag(&fid->tag, UDF_TAG_FID)) break;
        uint32_t name_off = off + 38 + fid->l_iu;
        uint32_t fid_len = (38 + fid->l_iu + fid->l_fi + 3) & ~3u;
        if (!(fid->chars & UDF_FID_DELETED)) {
            if (name_off + fid->l_fi <= dir.dir_len && fid->l_fi >= 1) {
                dstring_to_name(dir.dir_data + name_off, fid->l_fi, fname, 256);
                /* Case-insensitive compare. */
                UINTN i;
                bool match = true;
                for (i = 0; fname[i] && name[i]; i++) {
                    char16_t a = fname[i], b = name[i];
                    if (a >= L'a' && a <= L'z') a -= 32;
                    if (b >= L'a' && b <= L'z') b -= 32;
                    if (a != b) { match = false; break; }
                }
                if (match && fname[i] == 0 && name[i] == 0) {
                    *icb_lba = fid->icb.location;
                    *is_dir = (fid->chars & UDF_FID_DIR) ? UDF_FT_DIR : UDF_FT_FILE;
                    return EFI_SUCCESS;
                }
            }
        }
        if (fid_len == 0) break;
        off += fid_len;
    }
    return EFI_NOT_FOUND;
}

/* ---------- EFI_FILE_PROTOCOL ---------- */

static void populate_file_handle(EFI_FILE_PROTOCOL* h);

static EFI_STATUS EFIAPI file_open(EFI_FILE_PROTOCOL* File, EFI_FILE_PROTOCOL** NewHandle,
                                   CHAR16* FileName, UINT64 OpenMode, UINT64 Attributes) {
    EFI_STATUS st;
    inode* parent = _CR(File, inode, proto);
    inode* ino;
    uint32_t icb = 0;
    uint8_t type = UDF_FT_FILE;

    UNUSED(Attributes);
    if (OpenMode & EFI_FILE_MODE_CREATE) return EFI_UNSUPPORTED;

    if (FileName[0] == L'\\' && FileName[1] == 0) {
        icb = parent->vol.root_icb_lba;
        type = UDF_FT_DIR;
    } else if (FileName[0] == L'.' && FileName[1] == 0) {
        icb = parent->icb_lba;
        type = parent->file_type;
    } else {
        /* Walk path components from root. */
        const char16_t* p = (const char16_t*)FileName;
        while (*p == L'\\') p++;
        inode* cur = parent;
        /* If path is absolute, start at root. */
        if (FileName[0] == L'\\') {
            st = bs->AllocatePool(EfiBootServicesData, sizeof(inode), (void**)&cur);
            if (EFI_ERROR(st)) return st;
            memset(cur, 0, sizeof(inode));
            new (cur) inode(parent->vol);
            populate_file_handle(&cur->proto);
            cur->icb_lba = parent->vol.root_icb_lba;
            cur->file_type = UDF_FT_DIR;
        }
        while (*p) {
            char16_t comp[256];
            UINTN n = 0;
            while (*p && *p != L'\\' && n < 255) comp[n++] = *p++;
            comp[n] = 0;
            while (*p == L'\\') p++;
            if (n == 0) continue;
            st = find_in_dir(*cur, comp, &icb, &type);
            if (EFI_ERROR(st)) {
                if (cur != parent) { cur->inode::~inode(); bs->FreePool(cur); }
                return st;
            }
            if (*p) {
                /* Intermediate component: load as directory and continue. */
                inode* next;
                st = bs->AllocatePool(EfiBootServicesData, sizeof(inode), (void**)&next);
                if (EFI_ERROR(st)) return st;
                memset(next, 0, sizeof(inode));
                new (next) inode(parent->vol);
                populate_file_handle(&next->proto);
                next->icb_lba = icb;
                next->file_type = type;
                if (cur != parent) { cur->inode::~inode(); bs->FreePool(cur); }
                cur = next;
            }
        }
        if (cur != parent) { cur->inode::~inode(); bs->FreePool(cur); }
    }

    st = bs->AllocatePool(EfiBootServicesData, sizeof(inode), (void**)&ino);
    if (EFI_ERROR(st)) return st;
    memset(ino, 0, sizeof(inode));
    new (ino) inode(parent->vol);
    populate_file_handle(&ino->proto);
    ino->icb_lba = icb;
    ino->file_type = type;

    /* Store basename for GetInfo. */
    {
        const char16_t* s = (const char16_t*)FileName;
        const char16_t* last = s;
        while (*s) { if (*s == L'\\') last = s + 1; s++; }
        UINTN len = 0;
        while (last[len] && len < 255) len++;
        ino->name = nullptr;
        bs->AllocatePool(EfiBootServicesData, (len + 1) * sizeof(char16_t), (void**)&ino->name);
        if (ino->name) {
            memcpy(ino->name, last, len * sizeof(char16_t));
            ino->name[len] = 0;
        }
    }

    *NewHandle = &ino->proto;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI file_close(EFI_FILE_PROTOCOL* File) {
    inode* ino = _CR(File, inode, proto);
    ino->inode::~inode();
    bs->FreePool(ino);
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI file_delete(EFI_FILE_PROTOCOL* File) {
    UNUSED(File);
    return EFI_UNSUPPORTED;
}

inode::~inode() {
    if (name) bs->FreePool(name);
    if (dir_data) bs->FreePool(dir_data);
    if (extents) bs->FreePool(extents);
}

static EFI_STATUS EFIAPI file_read(EFI_FILE_PROTOCOL* File, UINTN* BufferSize, VOID* Buffer) {
    EFI_STATUS st;
    inode* ino = _CR(File, inode, proto);
    if (!ino->loaded) {
        st = load_inode(*ino);
        if (EFI_ERROR(st)) return st;
    }
    if (ino->file_type == UDF_FT_DIR) {
        /* Enumerate FIDs into EFI_FILE_INFO records. */
        st = load_dir_data(*ino);
        if (EFI_ERROR(st)) return st;
        if (ino->position >= ino->dir_len) { *BufferSize = 0; return EFI_SUCCESS; }

        uint32_t off = (uint32_t)ino->position;
        udf_fid* fid = (udf_fid*)(ino->dir_data + off);
        if (!valid_tag(&fid->tag, UDF_TAG_FID)) { *BufferSize = 0; return EFI_SUCCESS; }
        uint32_t name_off = off + 38 + fid->l_iu;
        uint32_t fid_len = (38 + fid->l_iu + fid->l_fi + 3) & ~3u;
        char16_t fname[256];
        if (fid->l_fi >= 1)
            dstring_to_name(ino->dir_data + name_off, fid->l_fi, fname, 256);
        else
            fname[0] = 0;
        UINTN need = offsetof(EFI_FILE_INFO, FileName[0]) + (UINTN)(udf_strlen(fname) + 1) * sizeof(char16_t);
        if (*BufferSize < need) { *BufferSize = need; return EFI_BUFFER_TOO_SMALL; }
        EFI_FILE_INFO* info = (EFI_FILE_INFO*)Buffer;
        memset(info, 0, need);
        info->Size = need;
        info->FileSize = 0;
        info->Attribute = (fid->chars & UDF_FID_DIR) ? EFI_FILE_DIRECTORY : 0;
        memcpy(info->FileName, fname, (udf_strlen(fname) + 1) * sizeof(char16_t));
        ino->position += fid_len ? fid_len : 4;
        *BufferSize = need;
        return EFI_SUCCESS;
    }

    if (ino->position >= ino->size) { *BufferSize = 0; return EFI_SUCCESS; }
    UINTN want = *BufferSize;
    if (want > ino->size - ino->position) want = (UINTN)(ino->size - ino->position);
    st = read_extents(*ino, ino->position, want, Buffer);
    if (EFI_ERROR(st)) return st;
    ino->position += want;
    *BufferSize = want;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI file_write(EFI_FILE_PROTOCOL* File, UINTN* BufferSize, VOID* Buffer) {
    UNUSED(File); UNUSED(BufferSize); UNUSED(Buffer);
    return EFI_UNSUPPORTED;
}

static EFI_STATUS EFIAPI file_set_position(EFI_FILE_PROTOCOL* File, UINT64 Position) {
    inode* ino = _CR(File, inode, proto);
    if (Position == 0xffffffffffffffffULL) {
        if (!ino->loaded) {
            EFI_STATUS st = load_inode(*ino);
            if (EFI_ERROR(st)) return st;
        }
        ino->position = ino->size;
    } else {
        ino->position = Position;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI file_get_position(EFI_FILE_PROTOCOL* File, UINT64* Position) {
    inode* ino = _CR(File, inode, proto);
    *Position = ino->position;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI file_get_info(EFI_FILE_PROTOCOL* File, EFI_GUID* InformationType,
                                       UINTN* BufferSize, VOID* Buffer) {
    EFI_STATUS st;
    inode* ino = _CR(File, inode, proto);
    EFI_GUID guid = EFI_FILE_INFO_ID;
    if (memcmp(InformationType, &guid, sizeof(EFI_GUID))) return EFI_UNSUPPORTED;
    if (!ino->loaded) {
        st = load_inode(*ino);
        if (EFI_ERROR(st)) return st;
    }
    static const char16_t empty[] = u"";
    const char16_t* nm = ino->name ? ino->name : empty;
    UINTN need = offsetof(EFI_FILE_INFO, FileName[0]) + (udf_strlen(nm) + 1) * sizeof(char16_t);
    if (*BufferSize < need) { *BufferSize = need; return EFI_BUFFER_TOO_SMALL; }
    EFI_FILE_INFO* info = (EFI_FILE_INFO*)Buffer;
    memset(info, 0, need);
    info->Size = need;
    info->FileSize = ino->size;
    info->Attribute = (ino->file_type == UDF_FT_DIR) ? EFI_FILE_DIRECTORY : 0;
    memcpy(info->FileName, nm, (udf_strlen(nm) + 1) * sizeof(char16_t));
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI file_set_info(EFI_FILE_PROTOCOL* File, EFI_GUID* InformationType,
                                       UINTN BufferSize, VOID* Buffer) {
    UNUSED(File); UNUSED(InformationType); UNUSED(BufferSize); UNUSED(Buffer);
    return EFI_UNSUPPORTED;
}

static EFI_STATUS EFIAPI file_flush(EFI_FILE_PROTOCOL* File) {
    UNUSED(File);
    return EFI_SUCCESS;
}

static void populate_file_handle(EFI_FILE_PROTOCOL* h) {
    h->Revision = EFI_FILE_PROTOCOL_REVISION;
    h->Open = file_open;
    h->Close = file_close;
    h->Delete = file_delete;
    h->Read = file_read;
    h->Write = file_write;
    h->GetPosition = file_get_position;
    h->SetPosition = file_set_position;
    h->GetInfo = file_get_info;
    h->SetInfo = file_set_info;
    h->Flush = file_flush;
}

static EFI_STATUS EFIAPI open_volume(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL* This, EFI_FILE_PROTOCOL** Root) {
    EFI_STATUS st;
    volume* vol = _CR(This, volume, proto);
    inode* ino;
    st = bs->AllocatePool(EfiBootServicesData, sizeof(inode), (void**)&ino);
    if (EFI_ERROR(st)) return st;
    memset(ino, 0, sizeof(inode));
    new (ino) inode(*vol);
    populate_file_handle(&ino->proto);
    ino->icb_lba = vol->root_icb_lba;
    ino->file_type = UDF_FT_DIR;
    *Root = &ino->proto;
    return EFI_SUCCESS;
}

/* ---------- Quibble protocol ---------- */

static EFI_STATUS EFIAPI get_arc_name(EFI_QUIBBLE_PROTOCOL* This, char* ArcName, UINTN* ArcNameLen) {
    volume* vol = _CR(This, volume, quibble_proto);
    static const char prefix[] = "udf(";
    static const unsigned int needed_len = sizeof(prefix) - 1 + 32 + 1; /* "udf(" + 32 hex + ")" */
    char* s;
    static const char hex[] = "0123456789abcdef";

    if (*ArcNameLen < needed_len) {
        *ArcNameLen = needed_len;
        return EFI_BUFFER_TOO_SMALL;
    }
    *ArcNameLen = needed_len;

    memcpy(ArcName, prefix, sizeof(prefix) - 1);
    s = ArcName + sizeof(prefix) - 1;
    for (unsigned int i = 0; i < 4; i++) {
        uint32_t v = vol->vol_id[i];
        for (int shift = 28; shift >= 0; shift -= 4) {
            *s++ = hex[(v >> shift) & 0xf];
        }
    }
    *s++ = ')';
    *s = 0;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI get_driver_name(EFI_QUIBBLE_PROTOCOL* This, CHAR16* DriverName, UINTN* DriverNameLen) {
    static const char16_t name[] = u"udfs";
    UNUSED(This);
    if (*DriverNameLen < sizeof(name)) {
        *DriverNameLen = sizeof(name);
        return EFI_BUFFER_TOO_SMALL;
    }
    *DriverNameLen = sizeof(name);
    memcpy(DriverName, name, sizeof(name));
    return EFI_SUCCESS;
}

/* ---------- driver binding ---------- */

static EFI_STATUS EFIAPI drv_supported(EFI_DRIVER_BINDING_PROTOCOL* This, EFI_HANDLE ControllerHandle,
                                       EFI_DEVICE_PATH_PROTOCOL* RemainingDevicePath) {
    EFI_STATUS st;
    EFI_BLOCK_IO_PROTOCOL* block;
    EFI_GUID block_guid = EFI_BLOCK_IO_PROTOCOL_GUID;
    EFI_GUID fs_guid = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
    void* dummy_fs = nullptr;
    UNUSED(RemainingDevicePath);

    if (!EFI_ERROR(bs->HandleProtocol(ControllerHandle, &fs_guid, &dummy_fs))) {
        return EFI_ALREADY_STARTED;
    }

    st = bs->OpenProtocol(ControllerHandle, &block_guid, (void**)&block, This->DriverBindingHandle,
                          ControllerHandle, EFI_OPEN_PROTOCOL_GET_PROTOCOL);
    if (EFI_ERROR(st)) return st;
    DBG("Supported called");
    if (!block->Media || block->Media->BlockSize == 0) {
        DBG("no media");
        bs->CloseProtocol(ControllerHandle, &block_guid, This->DriverBindingHandle, ControllerHandle);
        return EFI_UNSUPPORTED;
    }

    if (!has_udf_signature(block)) {
        DBG("no signature");
        bs->CloseProtocol(ControllerHandle, &block_guid, This->DriverBindingHandle, ControllerHandle);
        return EFI_UNSUPPORTED;
    }
    DBG("signature OK");
    bs->CloseProtocol(ControllerHandle, &block_guid, This->DriverBindingHandle, ControllerHandle);
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI drv_start(EFI_DRIVER_BINDING_PROTOCOL* This, EFI_HANDLE ControllerHandle,
                                   EFI_DEVICE_PATH_PROTOCOL* RemainingDevicePath) {
    EFI_STATUS st;
    EFI_BLOCK_IO_PROTOCOL* block;
    EFI_GUID block_guid = EFI_BLOCK_IO_PROTOCOL_GUID;
    EFI_GUID fs_guid = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
    EFI_GUID quibble_guid = EFI_QUIBBLE_PROTOCOL_GUID;
    volume* vol;
    UNUSED(RemainingDevicePath);

    st = bs->OpenProtocol(ControllerHandle, &block_guid, (void**)&block, This->DriverBindingHandle,
                          ControllerHandle, EFI_OPEN_PROTOCOL_GET_PROTOCOL);
    if (EFI_ERROR(st)) return st;

    st = bs->AllocatePool(EfiBootServicesData, sizeof(volume), (void**)&vol);
    if (EFI_ERROR(st)) goto fail;
    memset(vol, 0, sizeof(volume));
    vol->controller = ControllerHandle;
    vol->block = block;
    vol->lbs = block->Media->BlockSize;

    do_print("UDF: probe_volume\n");
    st = probe_volume(*vol);
    if (EFI_ERROR(st)) { do_print("UDF: probe failed\n"); bs->FreePool(vol); goto fail; }

    vol->proto.Revision = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_REVISION;
    vol->proto.OpenVolume = open_volume;
    vol->quibble_proto.GetArcName = get_arc_name;
    vol->quibble_proto.GetWindowsDriverName = get_driver_name;

    st = bs->InstallMultipleProtocolInterfaces(&ControllerHandle, &fs_guid, &vol->proto,
                                                &quibble_guid, &vol->quibble_proto, nullptr);
    if (EFI_ERROR(st)) { do_print("UDF: install failed\n"); bs->FreePool(vol); goto fail; }
    do_print("UDF: volume installed OK\n");
    return EFI_SUCCESS;

fail:
    bs->CloseProtocol(ControllerHandle, &block_guid, This->DriverBindingHandle, ControllerHandle);
    return st;
}

static EFI_STATUS EFIAPI drv_stop(EFI_DRIVER_BINDING_PROTOCOL* This, EFI_HANDLE ControllerHandle,
                                  UINTN NumberOfChildren, EFI_HANDLE* ChildHandleBuffer) {
    UNUSED(This); UNUSED(ControllerHandle); UNUSED(NumberOfChildren); UNUSED(ChildHandleBuffer);
    return EFI_UNSUPPORTED;
}

static void get_info_protocol(EFI_HANDLE image_handle) {
    EFI_GUID guid = EFI_QUIBBLE_INFO_PROTOCOL_GUID;
    EFI_HANDLE* handles = NULL;
    UINTN count;
    EFI_STATUS st;
    st = bs->LocateHandleBuffer(ByProtocol, &guid, NULL, &count, &handles);
    if (EFI_ERROR(st)) return;
    for (UINTN i = 0; i < count; i++) {
        st = bs->OpenProtocol(handles[i], &guid, (void**)&info_proto, image_handle, NULL,
                              EFI_OPEN_PROTOCOL_BY_HANDLE_PROTOCOL);
        if (!EFI_ERROR(st)) break;
    }
    bs->FreePool(handles);
}

extern "C"
EFI_STATUS EFIAPI efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE* SystemTable) {
    EFI_STATUS st;
    EFI_GUID guid = EFI_DRIVER_BINDING_PROTOCOL_GUID;
    systable = SystemTable;
    bs = SystemTable->BootServices;
    get_info_protocol(ImageHandle);
    DBG("driver entry");
    drvbind.Supported = drv_supported;
    drvbind.Start = drv_start;
    drvbind.Stop = drv_stop;
    drvbind.Version = 0x10;
    drvbind.ImageHandle = ImageHandle;
    drvbind.DriverBindingHandle = ImageHandle;
    st = bs->InstallProtocolInterface(&drvbind.DriverBindingHandle, &guid,
                                      EFI_NATIVE_INTERFACE, &drvbind);
    if (EFI_ERROR(st)) return st;

    /* Proactively bind to every BlockIo handle carrying a UDF signature.
     * Relying solely on ConnectController is fragile for CD-ROM handles. */
    {
        EFI_GUID block_guid = EFI_BLOCK_IO_PROTOCOL_GUID;
        EFI_HANDLE* hs = NULL; UINTN n = 0;
        if (!EFI_ERROR(bs->LocateHandleBuffer(ByProtocol, &block_guid, NULL, &n, &hs))) {
            for (UINTN i = 0; i < n; i++) {
                if (!EFI_ERROR(drv_supported(&drvbind, hs[i], NULL)))
                    drv_start(&drvbind, hs[i], NULL);
            }
            bs->FreePool(hs);
        }
    }
    return EFI_SUCCESS;
}

