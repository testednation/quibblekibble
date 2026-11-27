/* Minimal read-only UDF driver for QuibbleKeeper.
 * Structures follow ECMA-167 3rd ed. / UDF 2.00. All fields little-endian.
 * Field offsets verified against bootchain-29706.iso with udf-definitive.js. */

#pragma once

#include <efi.h>
#include <stdint.h>

/* Descriptor tag identifiers (ECMA-167 4/7.2) */
#define UDF_TAG_PVD     1
#define UDF_TAG_AVDP    2
#define UDF_TAG_VDP     3
#define UDF_TAG_IUD     4
#define UDF_TAG_PDS     5
#define UDF_TAG_LVD     6
#define UDF_TAG_USD     7
#define UDF_TAG_TERM    8
#define UDF_TAG_LVID    9
#define UDF_TAG_FSD     256     /* 0x100 */
#define UDF_TAG_FID     257     /* 0x101 */
#define UDF_TAG_FE      261     /* 0x105 */
#define UDF_TAG_EFE     266     /* 0x10a */

/* ICB file types (ECMA-167 4/14.6) */
#define UDF_FT_DIR      4
#define UDF_FT_FILE     5

/* Allocation descriptor type (ICB flags bits 0-2) */
#define UDF_AD_SHORT    0
#define UDF_AD_LONG     1
#define UDF_AD_EXT      2
#define UDF_AD_INLINE   3

#pragma pack(push, 1)

/* Descriptor tag: 16 bytes */
struct udf_tag {
    uint16_t id;            /* +0 */
    uint8_t version;        /* +2 */
    uint8_t reserved1;      /* +3 */
    uint8_t checksum;       /* +4 */
    uint8_t reserved2;      /* +5 */
    uint16_t serial;        /* +6 */
    uint16_t crc;           /* +8 */
    uint16_t crc_len;       /* +10 */
    uint32_t location;      /* +12 */
};

/* extent_ad: 8 bytes */
struct udf_extent_ad {
    uint32_t length;        /* +0 */
    uint32_t location;      /* +4 */
};

/* long_ad: 16 bytes */
struct udf_long_ad {
    uint32_t length;        /* +0 */
    uint32_t location;      /* +4 */
    uint16_t partition;     /* +8 */
    uint8_t impl_use[6];    /* +10 */
};

/* short_ad: 8 bytes */
struct udf_short_ad {
    uint32_t length;        /* +0 (low 30 bits = bytes, top 2 = type) */
    uint32_t location;      /* +4 (partition-relative LBA) */
};

/* Anchor Volume Descriptor Pointer */
struct udf_avdp {
    udf_tag tag;            /* +0 */
    udf_extent_ad main_vds; /* +16 */
    udf_extent_ad rsrv_vds; /* +24 */
};

/* Logical Volume Descriptor (relevant prefix) */
struct udf_lvd {
    udf_tag tag;            /* +0 */
    uint8_t _pad[212 - 16]; /* +16 .. +211 */
    uint32_t lbs;           /* +212 */
    uint8_t _pad2[248 - 216];/* +216 .. +247 */
    udf_long_ad fsd;        /* +248 */
};

/* Partition Descriptor (relevant prefix) */
struct udf_pds {
    udf_tag tag;            /* +0 */
    uint8_t _pad[188 - 16]; /* +16 .. +187 */
    uint32_t start;         /* +188 */
    uint32_t length;        /* +192 */
};

/* File Set Descriptor (relevant prefix) */
struct udf_fsd {
    udf_tag tag;            /* +0 */
    uint8_t _pad[400 - 16]; /* +16 .. +399 */
    udf_long_ad root_icb;   /* +400 */
};

/* ICB tag: 20 bytes at +16 of a File Entry */
struct udf_icb_tag {
    uint32_t prior_entries; /* +16 */
    uint16_t strategy;      /* +20 */
    uint8_t strategy_param[2];/* +22 */
    uint16_t max_entries;   /* +24 */
    uint8_t reserved;       /* +26 */
    uint8_t file_type;      /* +27 */
    uint8_t parent_icb[6];  /* +28 */
    uint16_t flags;         /* +34 */
};

/* File Entry (tag 261) */
struct udf_fe {
    udf_tag tag;            /* +0 */
    udf_icb_tag icb;        /* +16 */
    uint8_t _pad[56 - 36];  /* +36 .. +55 */
    uint64_t info_len;      /* +56 */
    uint8_t _pad2[168 - 64];/* +64 .. +167 */
    uint32_t l_ea;          /* +168 */
    uint32_t l_ad;          /* +172 */
    /* extended attributes at +176, then allocation descriptors at +176+l_ea */
};

/* Extended File Entry (tag 266) */
struct udf_efe {
    udf_tag tag;            /* +0 */
    udf_icb_tag icb;        /* +16 */
    uint8_t _pad[56 - 36];  /* +36 .. +55 */
    uint64_t info_len;      /* +56 */
    uint64_t object_size;   /* +64 */
    uint8_t _pad2[208 - 72];/* +72 .. +207 */
    uint32_t l_ea;          /* +208 */
    uint32_t l_ad;          /* +212 */
    /* extended attributes at +216, then allocation descriptors at +216+l_ea */
};

/* File Identifier Descriptor */
struct udf_fid {
    udf_tag tag;            /* +0 */
    uint16_t version;       /* +16 */
    uint8_t chars;          /* +18 (bit 1 = directory) */
    uint8_t l_fi;           /* +19 */
    udf_long_ad icb;        /* +20 */
    uint16_t l_iu;          /* +36 */
    /* implementation use at +38, then identifier at +38+l_iu */
};

#pragma pack(pop)

#define UDF_FID_DIR     0x02
#define UDF_FID_PARENT  0x08
#define UDF_FID_DELETED 0x04

/* CS0 dstring compression identifiers */
#define UDF_DSTRING_8BIT  8
#define UDF_DSTRING_16BIT 16

#define UDF_AVDP_SECTOR  256
