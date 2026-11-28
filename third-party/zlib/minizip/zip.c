/* zip.c -- IO on .zip files using zlib
   Version 1.1, February 14h, 2010
   part of the MiniZip project - ( http://www.winimage.com/zLibDll/minizip.html )

         Copyright (C) 1998-2010 Gilles Vollant (minizip) ( http://www.winimage.com/zLibDll/minizip.html )

         Modifications for Zip64 support
         Copyright (C) 2009-2010 Mathias Svensson ( http://result42.com )

         For more info read MiniZip_info.txt

   ---------------------------------------------------------------------------

   Condition of use and distribution are the same than zlib :

  This software is provided 'as-is', without any express or implied
  warranty.  In no event will the authors be held liable for any damages
  arising from the use of this software.

  Permission is granted to anyone to use this software for any purpose,
  including commercial applications, and to alter it and redistribute it
  freely, subject to the following restrictions:

  1. The origin of this software must not be misrepresented; you must not
     claim that you wrote the original software. If you use this software
     in a product, an acknowledgment in the product documentation would be
     appreciated but is not required.
  2. Altered source versions must be plainly marked as such, and must not be
     misrepresented as being the original software.
  3. This notice may not be removed or altered from any source distribution.

        ---------------------------------------------------------------------------

        Changes

   See header of zip.h

   NOTE: This is a clean-room, self-contained zip WRITER that keeps the
   MiniZip public API and zip64 streaming layout. It uses the vendored
   ioapi.c file functions and zlib deflate.
*/

#if defined(_WIN32) && (!(defined(_CRT_SECURE_NO_WARNINGS)))
#define _CRT_SECURE_NO_WARNINGS
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>

#include "zlib.h"
#include "zip.h"

#ifndef local
#define local static
#endif

#ifndef VERSIONMADEBY
# define VERSIONMADEBY (0x002D) /* DOS + zip version 4.5 */
#endif

#ifndef Z_BUFSIZE
#define Z_BUFSIZE (64*1024)
#endif

#ifndef Z_MAXFILENAMEINZIP
#define Z_MAXFILENAMEINZIP (256)
#endif

#ifndef ALLOC
# define ALLOC(size) (malloc(size))
#endif
#ifndef TRYFREE
# define TRYFREE(p) { if (p) free(p); (p) = NULL; }
#endif

#ifndef SEEK_CUR
#define SEEK_CUR 1
#endif
#ifndef SEEK_END
#define SEEK_END 2
#endif
#ifndef SEEK_SET
#define SEEK_SET 0
#endif

#define SIZEDATA_INDATABLOCK (4096-(4*4))

#define LOCALHEADERMAGIC    (0x04034b50)
#define CENTRALHEADERMAGIC  (0x02014b50)
#define ENDHEADERMAGIC      (0x06054b50)
#define ZIP64ENDHEADERMAGIC     (0x06064b50)
#define ZIP64ENDLOCHEADERMAGIC  (0x07064b50)
#define DESCRIPTORHEADERMAGIC   (0x08074b50)

#define ZIP64_EXTRA_ID  (0x0001)

static void zi_write_u16(unsigned char* p, unsigned v)
{
    p[0] = (unsigned char)(v & 0xFF);
    p[1] = (unsigned char)((v >> 8) & 0xFF);
}

static void zi_write_u32(unsigned char* p, unsigned long v)
{
    p[0] = (unsigned char)(v & 0xFF);
    p[1] = (unsigned char)((v >> 8) & 0xFF);
    p[2] = (unsigned char)((v >> 16) & 0xFF);
    p[3] = (unsigned char)((v >> 24) & 0xFF);
}

static void zi_write_u64(unsigned char* p, ZPOS64_T v)
{
    int i;
    for (i = 0; i < 8; ++i) {
        p[i] = (unsigned char)((v >> (8 * i)) & 0xFF);
    }
}

static char* zi_strdup(const char* s)
{
    char* p;
    size_t n;
    if (s == NULL) {
        return NULL;
    }
    n = strlen(s) + 1;
    p = (char*)malloc(n);
    if (p != NULL) {
        memcpy(p, s, n);
    }
    return p;
}

/* A single collected central-directory entry. */
typedef struct zip_entry_s {
    char* filename;
    uLong versionMadeBy;
    uLong versionNeeded;
    uLong flag;
    int method;
    uLong dosTime;
    uLong dosDate;
    uLong crc32;
    ZPOS64_T csize;
    ZPOS64_T usize;
    ZPOS64_T localHeaderOffset;
    uLong internal_fa;
    uLong external_fa;
    char* comment;
    uInt size_comment;
    char* extrafield_global;
    uInt size_extrafield_global;
} zip_entry_t;

typedef struct zip_internal_s {
    zlib_filefunc64_32_def z_filefunc;
    voidpf filestream;
    ZPOS64_T begin_pos;
    ZPOS64_T number_entry;

    int in_opened_file_inzip;

    /* current file being written */
    int method;
    int raw;
    uLong dosDate;
    uLong dosTime;
    uLong crc32;
    ZPOS64_T pos_local_header;
    ZPOS64_T pos_zip64extrainfo;
    ZPOS64_T totalCompressedData;
    ZPOS64_T totalUncompressedData;
    uLong flag;
    uLong versionMadeBy;
    uLong internal_fa;
    uLong external_fa;
    char* filename;
    char* comment;
    uInt size_comment;
    char* extrafield_global;
    uInt size_extrafield_global;

    z_stream stream;
    int stream_initialised;

    /* collected central directory */
    zip_entry_t* entries;
    size_t num_entries;
    size_t cap_entries;

    char* globalcomment;
} zip_internal_t;

static int zi_is_large_file(ZPOS64_T v)
{
    return v >= (ZPOS64_T)0xFFFFFFFF;
}

static uLong zi_dos_date(const zip_fileinfo* zipfi)
{
    if (zipfi != NULL && zipfi->dosDate != 0) {
        return zipfi->dosDate;
    }
    if (zipfi != NULL) {
        int year = zipfi->tmz_date.tm_year;
        if (year >= 1980 && year <= 2044) {
            return (((uLong)(year - 1980)) << 25)
                 | (((uLong)(zipfi->tmz_date.tm_mon + 1)) << 21)
                 | (((uLong)zipfi->tmz_date.tm_mday) << 16)
                 | (((uLong)zipfi->tmz_date.tm_hour) << 11)
                 | (((uLong)zipfi->tmz_date.tm_min) << 5)
                 | (((uLong)(zipfi->tmz_date.tm_sec / 2)) & 0x1F);
        }
    }
    {
        time_t t = time(NULL);
        struct tm* ltm = localtime(&t);
        if (ltm != NULL && (ltm->tm_year + 1900) >= 1980 && (ltm->tm_year + 1900) <= 2044) {
            return (((uLong)(ltm->tm_year + 1900 - 1980)) << 25)
                 | (((uLong)(ltm->tm_mon + 1)) << 21)
                 | (((uLong)ltm->tm_mday) << 16)
                 | (((uLong)ltm->tm_hour) << 11)
                 | (((uLong)ltm->tm_min) << 5)
                 | (((uLong)(ltm->tm_sec / 2)) & 0x1F);
        }
    }
    return (((uLong)0) << 25) | (((uLong)1) << 21) | (((uLong)1) << 16); /* 1980-01-01 */
}

static int zi_push_entry(zip_internal_t* zi, zip_entry_t* entry)
{
    if (zi->num_entries == zi->cap_entries) {
        size_t newcap = zi->cap_entries == 0 ? 16 : zi->cap_entries * 2;
        zip_entry_t* ne = (zip_entry_t*)realloc(zi->entries, newcap * sizeof(zip_entry_t));
        if (ne == NULL) {
            return ZIP_INTERNALERROR;
        }
        zi->entries = ne;
        zi->cap_entries = newcap;
    }
    zi->entries[zi->num_entries] = *entry;
    memset(entry, 0, sizeof(*entry));
    zi->num_entries++;
    return ZIP_OK;
}

static void zi_free_entries(zip_internal_t* zi)
{
    size_t i;
    for (i = 0; i < zi->num_entries; ++i) {
        TRYFREE(zi->entries[i].filename);
        TRYFREE(zi->entries[i].comment);
        TRYFREE(zi->entries[i].extrafield_global);
    }
    TRYFREE(zi->entries);
    zi->num_entries = 0;
    zi->cap_entries = 0;
}

static zipFile zipOpenInternal(const void* pathname, int append, zipcharpc* globalcomment,
                               zlib_filefunc64_32_def* pzlib_filefunc64_32_def)
{
    zip_internal_t ziinit;
    zip_internal_t* zi;
    int mode;

    memset(&ziinit, 0, sizeof(ziinit));
    if (pzlib_filefunc64_32_def == NULL) {
        fill_fopen64_filefunc(&ziinit.z_filefunc.zfile_func64);
    } else {
        ziinit.z_filefunc = *pzlib_filefunc64_32_def;
    }

    if (append == APPEND_STATUS_CREATE) {
        mode = ZLIB_FILEFUNC_MODE_READ | ZLIB_FILEFUNC_MODE_WRITE | ZLIB_FILEFUNC_MODE_CREATE;
    } else {
        mode = ZLIB_FILEFUNC_MODE_READ | ZLIB_FILEFUNC_MODE_WRITE | ZLIB_FILEFUNC_MODE_EXISTING;
    }
    ziinit.filestream = ZOPEN64(ziinit.z_filefunc, pathname, mode);
    if (ziinit.filestream == NULL) {
        return NULL;
    }

    if (append == APPEND_STATUS_CREATEAFTER) {
        ZSEEK64(ziinit.z_filefunc, ziinit.filestream, 0, SEEK_END);
    }

    ziinit.begin_pos = ZTELL64(ziinit.z_filefunc, ziinit.filestream);

    zi = (zip_internal_t*)ALLOC(sizeof(zip_internal_t));
    if (zi == NULL) {
        ZCLOSE64(ziinit.z_filefunc, ziinit.filestream);
        return NULL;
    }
    *zi = ziinit;
    if (globalcomment != NULL) {
        zi->globalcomment = zi_strdup(*globalcomment);
    }
    return (zipFile)zi;
}

extern zipFile ZEXPORT zipOpen3(const void* pathname, int append, zipcharpc* globalcomment,
                                zlib_filefunc64_32_def* pzlib_filefunc64_32_def)
{
    return zipOpenInternal(pathname, append, globalcomment, pzlib_filefunc64_32_def);
}

extern zipFile ZEXPORT zipOpen2(const char* pathname, int append, zipcharpc* globalcomment,
                                zlib_filefunc_def* pzlib_filefunc_def)
{
    zlib_filefunc64_32_def f64_32;
    fill_zlib_filefunc64_32_def_from_filefunc32(&f64_32, pzlib_filefunc_def);
    return zipOpenInternal(pathname, append, globalcomment, &f64_32);
}

extern zipFile ZEXPORT zipOpen2_64(const void* pathname, int append, zipcharpc* globalcomment,
                                   zlib_filefunc64_def* pzlib_filefunc_def)
{
    zlib_filefunc64_32_def f64_32;
    memset(&f64_32, 0, sizeof(f64_32));
    f64_32.zfile_func64 = *pzlib_filefunc_def;
    return zipOpenInternal(pathname, append, globalcomment, &f64_32);
}

extern zipFile ZEXPORT zipOpen(const char* pathname, int append)
{
    return zipOpenInternal(pathname, append, NULL, NULL);
}

extern zipFile ZEXPORT zipOpen64(const void* pathname, int append)
{
    return zipOpenInternal(pathname, append, NULL, NULL);
}

/* Writes the local file header for the current file. Always zip64-capable:
   version 45, data-descriptor bit set, 0xFFFFFFFF sizes plus a zip64 extra
   field whose 64-bit sizes are patched at close time. */
static int zi_write_local_header(zip_internal_t* zi, const char* filename,
                                 uInt size_extrafield_local, const void* extrafield_local)
{
    size_t fnlen = filename == NULL ? 0 : strlen(filename);
    if (fnlen > 0xFFFF) {
        return ZIP_PARAMERROR;
    }
    {
        size_t total = 30 + fnlen + size_extrafield_local + 20;
        unsigned char* buf = (unsigned char*)ALLOC(total);
        size_t pos = 0;
        uLong versionNeeded = 45;

        if (buf == NULL) {
            return ZIP_INTERNALERROR;
        }

        zi_write_u32(buf + 0, LOCALHEADERMAGIC);
        zi_write_u16(buf + 4, (unsigned)versionNeeded);
        zi_write_u16(buf + 6, (unsigned)zi->flag);
        zi_write_u16(buf + 8, (unsigned)zi->method);
        zi_write_u16(buf + 10, (unsigned)zi->dosTime);
        zi_write_u16(buf + 12, (unsigned)zi->dosDate);
        zi_write_u32(buf + 14, 0);             /* crc-32, unknown while streaming */
        zi_write_u32(buf + 18, 0xFFFFFFFF);    /* compressed size */
        zi_write_u32(buf + 22, 0xFFFFFFFF);    /* uncompressed size */
        zi_write_u16(buf + 26, (unsigned)fnlen);
        zi_write_u16(buf + 28, (unsigned)(size_extrafield_local + 20));

        pos = 30;
        if (fnlen > 0) {
            memcpy(buf + pos, filename, fnlen);
            pos += fnlen;
        }
        if (size_extrafield_local > 0 && extrafield_local != NULL) {
            memcpy(buf + pos, extrafield_local, size_extrafield_local);
            pos += size_extrafield_local;
        }

        /* zip64 extended info extra field: id(2) + size(2) + usize(8) + csize(8). */
        zi_write_u16(buf + pos, ZIP64_EXTRA_ID);
        zi_write_u16(buf + pos + 2, 16);
        /* record where the usize field lands so we can patch it on close. */
        zi->pos_zip64extrainfo = zi->pos_local_header + (ZPOS64_T)(pos + 4);
        zi_write_u64(buf + pos + 4, 0);
        zi_write_u64(buf + pos + 12, 0);

        if (ZWRITE64(zi->z_filefunc, zi->filestream, buf, (uLong)total) != total) {
            TRYFREE(buf);
            return ZIP_ERRNO;
        }
        TRYFREE(buf);
    }
    return ZIP_OK;
}

extern int ZEXPORT zipOpenNewFileInZip4_64(zipFile file, const char* filename,
                                           const zip_fileinfo* zipfi,
                                           const void* extrafield_local, uInt size_extrafield_local,
                                           const void* extrafield_global, uInt size_extrafield_global,
                                           const char* comment, int method, int level, int raw,
                                           int windowBits, int memLevel, int strategy,
                                           const char* password, uLong crcForCrypting,
                                           uLong versionMadeBy, uLong flagBase, int zip64)
{
    zip_internal_t* zi = (zip_internal_t*)file;
    int err;

    (void)password;
    (void)crcForCrypting;
    (void)zip64;

    if (zi == NULL || zi->in_opened_file_inzip == 1) {
        return ZIP_PARAMERROR;
    }

    if (level == 0) {
        method = 0; /* stored */
    }
    if (method != 0 && method != Z_DEFLATED) {
        return ZIP_PARAMERROR;
    }

    zi->method = method;
    zi->raw = raw;
    zi->crc32 = 0;
    zi->totalCompressedData = 0;
    zi->totalUncompressedData = 0;
    zi->pos_zip64extrainfo = 0;
    zi->internal_fa = zipfi != NULL ? zipfi->internal_fa : 0;
    zi->external_fa = zipfi != NULL ? zipfi->external_fa : 0;
    zi->versionMadeBy = versionMadeBy != 0 ? versionMadeBy : VERSIONMADEBY;
    zi->flag = flagBase;

    /* UTF-8 language encoding flag when the name contains non-ASCII bytes. */
    if (filename != NULL) {
        const unsigned char* p = (const unsigned char*)filename;
        int ascii = 1;
        for (; *p; ++p) {
            if (*p >= 0x80) {
                ascii = 0;
                break;
            }
        }
        if (!ascii) {
            zi->flag |= (1u << 11);
        }
    }
    /* We stream, so sizes/CRC are stored in the data descriptor. */
    zi->flag |= 8;

    {
        uLong d = zi_dos_date(zipfi);
        zi->dosTime = d & 0xFFFF;
        zi->dosDate = (d >> 16) & 0xFFFF;
    }

    TRYFREE(zi->filename);
    TRYFREE(zi->comment);
    TRYFREE(zi->extrafield_global);
    zi->filename = zi_strdup(filename != NULL ? filename : "");
    zi->comment = zi_strdup(comment != NULL ? comment : "");
    zi->size_comment = comment == NULL ? 0 : (uInt)strlen(comment);
    if (size_extrafield_global > 0 && extrafield_global != NULL) {
        zi->extrafield_global = (char*)ALLOC(size_extrafield_global);
        if (zi->extrafield_global == NULL) {
            return ZIP_INTERNALERROR;
        }
        memcpy(zi->extrafield_global, extrafield_global, size_extrafield_global);
        zi->size_extrafield_global = size_extrafield_global;
    } else {
        zi->extrafield_global = NULL;
        zi->size_extrafield_global = 0;
    }

    zi->pos_local_header = ZTELL64(zi->z_filefunc, zi->filestream);
    err = zi_write_local_header(zi, zi->filename, size_extrafield_local, extrafield_local);
    if (err != ZIP_OK) {
        return err;
    }

    if (raw == 0 && method != 0) {
        int wbits = windowBits != 0 ? windowBits : -MAX_WBITS;
        if (wbits > 0) {
            wbits = -wbits;
        }
        if (memLevel < 1) {
            memLevel = DEF_MEM_LEVEL;
        }
        zi->stream.zalloc = (alloc_func)0;
        zi->stream.zfree = (free_func)0;
        zi->stream.opaque = (voidpf)0;
        err = deflateInit2(&zi->stream, level, Z_DEFLATED, wbits, memLevel,
                           strategy == 0 ? Z_DEFAULT_STRATEGY : strategy);
        if (err != Z_OK) {
            return ZIP_INTERNALERROR;
        }
        zi->stream_initialised = 1;
    }

    zi->in_opened_file_inzip = 1;
    return ZIP_OK;
}

extern int ZEXPORT zipOpenNewFileInZip4(zipFile file, const char* filename,
                                        const zip_fileinfo* zipfi,
                                        const void* extrafield_local, uInt size_extrafield_local,
                                        const void* extrafield_global, uInt size_extrafield_global,
                                        const char* comment, int method, int level, int raw,
                                        int windowBits, int memLevel, int strategy,
                                        const char* password, uLong crcForCrypting,
                                        uLong versionMadeBy, uLong flagBase)
{
    return zipOpenNewFileInZip4_64(file, filename, zipfi, extrafield_local, size_extrafield_local,
                                   extrafield_global, size_extrafield_global, comment, method, level,
                                   raw, windowBits, memLevel, strategy, password, crcForCrypting,
                                   versionMadeBy, flagBase, 0);
}

extern int ZEXPORT zipOpenNewFileInZip3(zipFile file, const char* filename,
                                        const zip_fileinfo* zipfi,
                                        const void* extrafield_local, uInt size_extrafield_local,
                                        const void* extrafield_global, uInt size_extrafield_global,
                                        const char* comment, int method, int level, int raw,
                                        int windowBits, int memLevel, int strategy,
                                        const char* password, uLong crcForCrypting)
{
    return zipOpenNewFileInZip4_64(file, filename, zipfi, extrafield_local, size_extrafield_local,
                                   extrafield_global, size_extrafield_global, comment, method, level,
                                   raw, windowBits, memLevel, strategy, password, crcForCrypting,
                                   VERSIONMADEBY, 0, 0);
}

extern int ZEXPORT zipOpenNewFileInZip3_64(zipFile file, const char* filename,
                                           const zip_fileinfo* zipfi,
                                           const void* extrafield_local, uInt size_extrafield_local,
                                           const void* extrafield_global, uInt size_extrafield_global,
                                           const char* comment, int method, int level, int raw,
                                           int windowBits, int memLevel, int strategy,
                                           const char* password, uLong crcForCrypting, int zip64)
{
    return zipOpenNewFileInZip4_64(file, filename, zipfi, extrafield_local, size_extrafield_local,
                                   extrafield_global, size_extrafield_global, comment, method, level,
                                   raw, windowBits, memLevel, strategy, password, crcForCrypting,
                                   VERSIONMADEBY, 0, zip64);
}

extern int ZEXPORT zipOpenNewFileInZip2(zipFile file, const char* filename,
                                        const zip_fileinfo* zipfi,
                                        const void* extrafield_local, uInt size_extrafield_local,
                                        const void* extrafield_global, uInt size_extrafield_global,
                                        const char* comment, int method, int level, int raw)
{
    return zipOpenNewFileInZip4_64(file, filename, zipfi, extrafield_local, size_extrafield_local,
                                   extrafield_global, size_extrafield_global, comment, method, level,
                                   raw, -MAX_WBITS, DEF_MEM_LEVEL, Z_DEFAULT_STRATEGY, NULL, 0,
                                   VERSIONMADEBY, 0, 0);
}

extern int ZEXPORT zipOpenNewFileInZip2_64(zipFile file, const char* filename,
                                           const zip_fileinfo* zipfi,
                                           const void* extrafield_local, uInt size_extrafield_local,
                                           const void* extrafield_global, uInt size_extrafield_global,
                                           const char* comment, int method, int level, int raw, int zip64)
{
    return zipOpenNewFileInZip4_64(file, filename, zipfi, extrafield_local, size_extrafield_local,
                                   extrafield_global, size_extrafield_global, comment, method, level,
                                   raw, -MAX_WBITS, DEF_MEM_LEVEL, Z_DEFAULT_STRATEGY, NULL, 0,
                                   VERSIONMADEBY, 0, zip64);
}

extern int ZEXPORT zipOpenNewFileInZip64(zipFile file, const char* filename,
                                         const zip_fileinfo* zipfi,
                                         const void* extrafield_local, uInt size_extrafield_local,
                                         const void* extrafield_global, uInt size_extrafield_global,
                                         const char* comment, int method, int level, int zip64)
{
    return zipOpenNewFileInZip4_64(file, filename, zipfi, extrafield_local, size_extrafield_local,
                                   extrafield_global, size_extrafield_global, comment, method, level,
                                   0, -MAX_WBITS, DEF_MEM_LEVEL, Z_DEFAULT_STRATEGY, NULL, 0,
                                   VERSIONMADEBY, 0, zip64);
}

extern int ZEXPORT zipOpenNewFileInZip(zipFile file, const char* filename,
                                       const zip_fileinfo* zipfi,
                                       const void* extrafield_local, uInt size_extrafield_local,
                                       const void* extrafield_global, uInt size_extrafield_global,
                                       const char* comment, int method, int level)
{
    return zipOpenNewFileInZip4_64(file, filename, zipfi, extrafield_local, size_extrafield_local,
                                   extrafield_global, size_extrafield_global, comment, method, level,
                                   0, -MAX_WBITS, DEF_MEM_LEVEL, Z_DEFAULT_STRATEGY, NULL, 0,
                                   VERSIONMADEBY, 0, 0);
}

extern int ZEXPORT zipWriteInFileInZip(zipFile file, const void* buf, unsigned len)
{
    zip_internal_t* zi = (zip_internal_t*)file;
    if (zi == NULL || zi->in_opened_file_inzip == 0 || buf == NULL) {
        return ZIP_PARAMERROR;
    }

    zi->crc32 = crc32(zi->crc32, (const Bytef*)buf, len);
    zi->totalUncompressedData += len;

    if (zi->method == 0) {
        if (ZWRITE64(zi->z_filefunc, zi->filestream, buf, len) != len) {
            return ZIP_ERRNO;
        }
        zi->totalCompressedData += len;
        return ZIP_OK;
    }

    {
        unsigned char outbuf[Z_BUFSIZE];
        zi->stream.next_in = (Bytef*)buf;
        zi->stream.avail_in = len;
        while (zi->stream.avail_in > 0) {
            uInt have;
            int err;
            zi->stream.next_out = outbuf;
            zi->stream.avail_out = Z_BUFSIZE;
            err = deflate(&zi->stream, Z_NO_FLUSH);
            if (err != Z_OK) {
                return ZIP_ERRNO;
            }
            have = Z_BUFSIZE - zi->stream.avail_out;
            if (have > 0) {
                if (ZWRITE64(zi->z_filefunc, zi->filestream, outbuf, have) != have) {
                    return ZIP_ERRNO;
                }
                zi->totalCompressedData += have;
            }
        }
    }
    return ZIP_OK;
}

extern int ZEXPORT zipCloseFileInZipRaw64(zipFile file, ZPOS64_T uncompressed_size, uLong crc32)
{
    zip_internal_t* zi = (zip_internal_t*)file;
    zip_entry_t entry;
    ZPOS64_T usize;
    uLong finalCrc;

    if (zi == NULL || zi->in_opened_file_inzip == 0) {
        return ZIP_PARAMERROR;
    }

    if (zi->stream_initialised) {
        unsigned char outbuf[Z_BUFSIZE];
        int err;
        do {
            uInt have;
            zi->stream.next_out = outbuf;
            zi->stream.avail_out = Z_BUFSIZE;
            err = deflate(&zi->stream, Z_FINISH);
            if (err != Z_OK && err != Z_STREAM_END) {
                deflateEnd(&zi->stream);
                zi->stream_initialised = 0;
                return ZIP_ERRNO;
            }
            have = Z_BUFSIZE - zi->stream.avail_out;
            if (have > 0) {
                if (ZWRITE64(zi->z_filefunc, zi->filestream, outbuf, have) != have) {
                    deflateEnd(&zi->stream);
                    zi->stream_initialised = 0;
                    return ZIP_ERRNO;
                }
                zi->totalCompressedData += have;
            }
        } while (err != Z_STREAM_END);
        deflateEnd(&zi->stream);
        zi->stream_initialised = 0;
    }

    usize = (uncompressed_size == 0 && crc32 == 0) ? zi->totalUncompressedData : uncompressed_size;
    finalCrc = (crc32 == 0) ? zi->crc32 : crc32;

    /* zip64 data descriptor: sig + crc(4) + csize(8) + usize(8). */
    {
        unsigned char dd[24];
        zi_write_u32(dd, DESCRIPTORHEADERMAGIC);
        zi_write_u32(dd + 4, finalCrc);
        zi_write_u64(dd + 8, zi->totalCompressedData);
        zi_write_u64(dd + 16, usize);
        if (ZWRITE64(zi->z_filefunc, zi->filestream, dd, 24) != 24) {
            return ZIP_ERRNO;
        }
    }

    /* Patch the 64-bit sizes in the local header zip64 extra field. */
    if (zi->pos_zip64extrainfo != 0) {
        ZPOS64_T cur = ZTELL64(zi->z_filefunc, zi->filestream);
        unsigned char sizes[16];
        ZSEEK64(zi->z_filefunc, zi->filestream, zi->pos_zip64extrainfo, SEEK_SET);
        zi_write_u64(sizes, usize);
        zi_write_u64(sizes + 8, zi->totalCompressedData);
        ZWRITE64(zi->z_filefunc, zi->filestream, sizes, 16);
        ZSEEK64(zi->z_filefunc, zi->filestream, cur, SEEK_SET);
    }

    memset(&entry, 0, sizeof(entry));
    entry.filename = zi->filename;
    entry.versionMadeBy = zi->versionMadeBy;
    entry.versionNeeded = 45;
    entry.flag = zi->flag;
    entry.method = zi->method;
    entry.dosTime = zi->dosTime;
    entry.dosDate = zi->dosDate;
    entry.crc32 = finalCrc;
    entry.csize = zi->totalCompressedData;
    entry.usize = usize;
    entry.localHeaderOffset = zi->pos_local_header;
    entry.internal_fa = zi->internal_fa;
    entry.external_fa = zi->external_fa;
    entry.comment = zi->comment;
    entry.size_comment = zi->size_comment;
    entry.extrafield_global = zi->extrafield_global;
    entry.size_extrafield_global = zi->size_extrafield_global;

    zi->filename = NULL;
    zi->comment = NULL;
    zi->extrafield_global = NULL;

    if (zi_push_entry(zi, &entry) != ZIP_OK) {
        return ZIP_INTERNALERROR;
    }

    zi->in_opened_file_inzip = 0;
    zi->number_entry++;
    return ZIP_OK;
}

extern int ZEXPORT zipCloseFileInZipRaw(zipFile file, uLong uncompressed_size, uLong crc32)
{
    return zipCloseFileInZipRaw64(file, (ZPOS64_T)uncompressed_size, crc32);
}

extern int ZEXPORT zipCloseFileInZip(zipFile file)
{
    return zipCloseFileInZipRaw64(file, 0, 0);
}

static int zipCloseInternal(zipFile file, const char* global_comment, uLong versionMadeBy)
{
    zip_internal_t* zi = (zip_internal_t*)file;
    size_t i;
    ZPOS64_T centralDirOffset;
    ZPOS64_T centralDirSize = 0;
    uLong entryCount;
    int zip64Archive = 0;

    (void)versionMadeBy;

    if (zi == NULL) {
        return ZIP_PARAMERROR;
    }
    if (zi->in_opened_file_inzip == 1) {
        return ZIP_PARAMERROR;
    }

    centralDirOffset = ZTELL64(zi->z_filefunc, zi->filestream);
    entryCount = (uLong)zi->num_entries;

    for (i = 0; i < zi->num_entries; ++i) {
        zip_entry_t* e = &zi->entries[i];
        size_t fnlen = strlen(e->filename);
        uInt zip64ExtraLen = 28; /* id(2)+size(2)+usize(8)+csize(8)+offset(8) */
        uInt extraLen = e->size_extrafield_global + zip64ExtraLen;
        size_t total = 46 + fnlen + extraLen + e->size_comment;
        unsigned char* buf = (unsigned char*)ALLOC(total);
        size_t pos = 0;

        if (buf == NULL) {
            return ZIP_INTERNALERROR;
        }

        zi_write_u32(buf + 0, CENTRALHEADERMAGIC);
        zi_write_u16(buf + 4, (unsigned)e->versionMadeBy);
        zi_write_u16(buf + 6, (unsigned)e->versionNeeded);
        zi_write_u16(buf + 8, (unsigned)e->flag);
        zi_write_u16(buf + 10, (unsigned)e->method);
        zi_write_u16(buf + 12, (unsigned)e->dosTime);
        zi_write_u16(buf + 14, (unsigned)e->dosDate);
        zi_write_u32(buf + 16, e->crc32);
        zi_write_u32(buf + 20, 0xFFFFFFFF); /* csize */
        zi_write_u32(buf + 24, 0xFFFFFFFF); /* usize */
        zi_write_u16(buf + 28, (unsigned)fnlen);
        zi_write_u16(buf + 30, (unsigned)extraLen);
        zi_write_u16(buf + 32, (unsigned)e->size_comment);
        zi_write_u16(buf + 34, 0); /* disk number start */
        zi_write_u16(buf + 36, (unsigned)e->internal_fa);
        zi_write_u32(buf + 38, e->external_fa);
        zi_write_u32(buf + 42, 0xFFFFFFFF); /* local header offset */

        pos = 46;
        memcpy(buf + pos, e->filename, fnlen);
        pos += fnlen;
        if (e->size_extrafield_global > 0) {
            memcpy(buf + pos, e->extrafield_global, e->size_extrafield_global);
            pos += e->size_extrafield_global;
        }
        zi_write_u16(buf + pos, ZIP64_EXTRA_ID);
        zi_write_u16(buf + pos + 2, 24);
        zi_write_u64(buf + pos + 4, e->usize);
        zi_write_u64(buf + pos + 12, e->csize);
        zi_write_u64(buf + pos + 20, e->localHeaderOffset);
        pos += 28;
        if (e->size_comment > 0) {
            memcpy(buf + pos, e->comment, e->size_comment);
            pos += e->size_comment;
        }

        if (ZWRITE64(zi->z_filefunc, zi->filestream, buf, (uLong)total) != total) {
            TRYFREE(buf);
            return ZIP_ERRNO;
        }
        TRYFREE(buf);
        centralDirSize += (ZPOS64_T)total;
    }

    if (entryCount >= 0xFFFF || zi_is_large_file(centralDirSize) || zi_is_large_file(centralDirOffset)) {
        zip64Archive = 1;
    }

    if (zip64Archive) {
        ZPOS64_T zip64EocdOffset = ZTELL64(zi->z_filefunc, zi->filestream);
        unsigned char rec[56];
        unsigned char loc[20];

        memset(rec, 0, sizeof(rec));
        zi_write_u32(rec, ZIP64ENDHEADERMAGIC);
        zi_write_u64(rec + 4, 44);
        zi_write_u16(rec + 12, VERSIONMADEBY);
        zi_write_u16(rec + 14, 45);
        zi_write_u32(rec + 16, 0); /* number of this disk */
        zi_write_u32(rec + 20, 0); /* disk with central directory */
        zi_write_u64(rec + 24, (ZPOS64_T)entryCount);
        zi_write_u64(rec + 32, (ZPOS64_T)entryCount);
        zi_write_u64(rec + 40, centralDirSize);
        zi_write_u64(rec + 48, centralDirOffset);
        if (ZWRITE64(zi->z_filefunc, zi->filestream, rec, 56) != 56) {
            return ZIP_ERRNO;
        }

        memset(loc, 0, sizeof(loc));
        zi_write_u32(loc, ZIP64ENDLOCHEADERMAGIC);
        zi_write_u32(loc + 4, 0);
        zi_write_u64(loc + 8, zip64EocdOffset);
        zi_write_u32(loc + 16, 1);
        if (ZWRITE64(zi->z_filefunc, zi->filestream, loc, 20) != 20) {
            return ZIP_ERRNO;
        }
    }

    /* Classic end-of-central-directory record. */
    {
        unsigned char end[22];
        const char* comment = global_comment != NULL ? global_comment : zi->globalcomment;
        uInt commentLen = comment == NULL ? 0 : (uInt)strlen(comment);
        if (commentLen > 0xFFFF) {
            commentLen = 0xFFFF;
        }
        zi_write_u32(end, ENDHEADERMAGIC);
        zi_write_u16(end + 4, 0);
        zi_write_u16(end + 6, 0);
        zi_write_u16(end + 8, entryCount >= 0xFFFF ? 0xFFFF : (unsigned)entryCount);
        zi_write_u16(end + 10, entryCount >= 0xFFFF ? 0xFFFF : (unsigned)entryCount);
        zi_write_u32(end + 12, zip64Archive ? 0xFFFFFFFF : (unsigned long)centralDirSize);
        zi_write_u32(end + 16, zip64Archive ? 0xFFFFFFFF : (unsigned long)centralDirOffset);
        zi_write_u16(end + 20, (unsigned)commentLen);
        if (ZWRITE64(zi->z_filefunc, zi->filestream, end, 22) != 22) {
            return ZIP_ERRNO;
        }
        if (commentLen > 0) {
            if (ZWRITE64(zi->z_filefunc, zi->filestream, comment, commentLen) != commentLen) {
                return ZIP_ERRNO;
            }
        }
    }

    ZCLOSE64(zi->z_filefunc, zi->filestream);

    zi_free_entries(zi);
    TRYFREE(zi->globalcomment);
    free(zi);
    return ZIP_OK;
}

extern int ZEXPORT zipClose_64(zipFile file, const char* global_comment)
{
    return zipCloseInternal(file, global_comment, VERSIONMADEBY);
}

extern int ZEXPORT zipClose2_64(zipFile file, const char* global_comment, uLong versionMadeBy)
{
    return zipCloseInternal(file, global_comment, versionMadeBy);
}

extern int ZEXPORT zipClose(zipFile file, const char* global_comment)
{
    return zipCloseInternal(file, global_comment, VERSIONMADEBY);
}

extern int ZEXPORT zipError(zipFile file)
{
    zip_internal_t* zi = (zip_internal_t*)file;
    if (zi == NULL) {
        return ZIP_PARAMERROR;
    }
    if (zi->filestream == NULL) {
        return ZIP_PARAMERROR;
    }
    return ZIP_OK;
}

/* Strip a known extra field block from an extra field buffer (used by
   callers that rebuild archives). Kept for API compatibility. */
extern int ZEXPORT zipRemoveExtraInfoBlock(char* pData, int* dataLen, short sHeader)
{
    int n = *dataLen;
    int pos = 0;
    while (pos + 4 <= n) {
        short header = (short)((unsigned char)pData[pos] | ((unsigned char)pData[pos + 1] << 8));
        int len = (int)((unsigned char)pData[pos + 2] | ((unsigned char)pData[pos + 3] << 8));
        if (header == sHeader) {
            int rest = n - (pos + 4 + len);
            if (rest > 0) {
                memmove(pData + pos, pData + pos + 4 + len, rest);
            }
            *dataLen = n - (4 + len);
            return ZIP_OK;
        }
        pos += 4 + len;
    }
    return ZIP_OK;
}
