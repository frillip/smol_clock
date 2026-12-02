#include "pic_store.h"

#include <stddef.h>
#include <string.h>

#include "sml/boot_crc.h"

#define READ_BYTES 512U

static const PicStoreFlash *flash;

// What each slot was last found to hold, kept until the slot is written or
// erased here: picfw is written by nothing else. Checking a 187 KB
// application again (its CRC, then its SHA-256 in software) held loop()
// ~0.6 s on the clock (2026-12-02), for each "update check" that found the
// files staged.
typedef struct
{
    bool known;   // checked since the last write or erase
    bool valid;   // ... and found valid, with this header
    PicFileHeader header;
    bool have_sha; // the whole file's SHA-256, once worked out
    uint8_t sha256[SHA256_BYTES];
} Known;

static Known known[2][PIC_STORE_SLOTS];

// pic_store_service(): the slot being checked, a little at a time.
typedef struct
{
    bool active;
    PicFileKind kind;
    uint8_t slot;
    uint32_t at;    // bytes of the file read so far
    uint32_t bytes; // the whole file's
    uint32_t crc;   // the image's (after the header)
    Sha256 sha;     // the whole file's
    PicFileHeader header;
} Warm;

static Warm warm;

static Known *known_of(PicFileKind kind, uint8_t slot)
{
    return (unsigned)kind < 2U && slot < PIC_STORE_SLOTS ? &known[kind][slot] : NULL;
}


static void forget(PicFileKind kind, uint8_t slot)
{
    Known *entry = known_of(kind, slot);

    if (entry != NULL)
    {
        memset(entry, 0, sizeof(*entry));
    }
    if (warm.active && warm.kind == kind && warm.slot == slot)
    {
        warm.active = false;
    }
}


void pic_store_init(const PicStoreFlash *new_flash)
{
    flash = new_flash;
    memset(known, 0, sizeof(known));
    memset(&warm, 0, sizeof(warm));
}


bool pic_store_present(void)
{
    return flash != NULL;
}


uint32_t pic_store_slot_offset(PicFileKind kind, uint8_t slot)
{
    return kind == PIC_FILE_APP ? PIC_STORE_APP_OFFSET + slot * PIC_STORE_APP_SLOT
                                : PIC_STORE_SPL_OFFSET + slot * PIC_STORE_SPL_SLOT;
}


uint32_t pic_store_slot_size(PicFileKind kind)
{
    return kind == PIC_FILE_APP ? PIC_STORE_APP_SLOT : PIC_STORE_SPL_SLOT;
}


// The CRC-32 of length bytes of the partition from offset (Sha256 too, if
// given). False if a read fails.
static bool scan(uint32_t offset, uint32_t length, uint32_t *crc, Sha256 *sha)
{
    uint8_t buffer[READ_BYTES];

    *crc = BOOT_CRC32_INIT;
    while (length != 0U)
    {
        uint32_t take = length < READ_BYTES ? length : READ_BYTES;

        if (!flash->read(offset, buffer, take))
        {
            return false;
        }
        *crc = boot_crc32_update(*crc, buffer, take);
        if (sha != NULL)
        {
            sha256_update(sha, buffer, take);
        }
        offset += take;
        length -= take;
    }
    *crc = ~*crc;
    return true;
}


// The slot's header, if it is one of this kind that fits the slot.
static bool read_header(PicFileKind kind, uint8_t slot, PicFileHeader *parsed)
{
    uint8_t header[PIC_FILE_HEADER_BYTES];

    return flash->read(pic_store_slot_offset(kind, slot), header, sizeof(header)) &&
           pic_file_parse(header, parsed) && parsed->kind == kind &&
           pic_file_bytes(parsed) <= pic_store_slot_size(kind);
}


static void know(PicFileKind kind, uint8_t slot, bool valid, const PicFileHeader *header,
                 const uint8_t *sha256)
{
    Known *entry = known_of(kind, slot);

    memset(entry, 0, sizeof(*entry));
    entry->known = true;
    entry->valid = valid;
    if (valid)
    {
        entry->header = *header;
        if (sha256 != NULL)
        {
            memcpy(entry->sha256, sha256, SHA256_BYTES);
            entry->have_sha = true;
        }
    }
}


void pic_store_service(uint32_t budget)
{
    uint8_t buffer[READ_BYTES];
    uint32_t base;

    if (flash == NULL)
    {
        return;
    }
    if (!warm.active)
    {
        for (unsigned kind = 0; kind < 2U && !warm.active; kind++)
        {
            for (uint8_t slot = 0; slot < PIC_STORE_SLOTS && !warm.active; slot++)
            {
                if (known[kind][slot].known)
                {
                    continue;
                }
                memset(&warm, 0, sizeof(warm));
                warm.kind = (PicFileKind)kind;
                warm.slot = slot;
                if (!read_header(warm.kind, slot, &warm.header))
                {
                    know(warm.kind, slot, false, NULL, NULL);
                    return; // a header read: enough for this pass
                }
                warm.active = true;
                warm.bytes = pic_file_bytes(&warm.header);
                warm.crc = BOOT_CRC32_INIT;
                sha256_start(&warm.sha);
            }
        }
        if (!warm.active)
        {
            return;
        }
    }
    base = pic_store_slot_offset(warm.kind, warm.slot);
    while (budget != 0U && warm.at < warm.bytes)
    {
        uint32_t take = warm.bytes - warm.at;

        take = take < READ_BYTES ? take : READ_BYTES;
        take = take < budget ? take : budget;
        if (!flash->read(base + warm.at, buffer, take))
        {
            warm.active = false;
            know(warm.kind, warm.slot, false, NULL, NULL);
            return;
        }
        sha256_update(&warm.sha, buffer, take);
        if (warm.at + take > PIC_FILE_HEADER_BYTES)
        {
            uint32_t skip = warm.at < PIC_FILE_HEADER_BYTES ? PIC_FILE_HEADER_BYTES - warm.at : 0U;

            warm.crc = boot_crc32_update(warm.crc, buffer + skip, take - skip);
        }
        warm.at += take;
        budget -= take;
    }
    if (warm.at == warm.bytes)
    {
        uint8_t digest[SHA256_BYTES];

        warm.active = false;
        sha256_finish(&warm.sha, digest);
        know(warm.kind, warm.slot, ~warm.crc == warm.header.crc32, &warm.header, digest);
    }
}


bool pic_store_settled(void)
{
    if (flash == NULL)
    {
        return true;
    }
    for (unsigned kind = 0; kind < 2U; kind++)
    {
        for (uint8_t slot = 0; slot < PIC_STORE_SLOTS; slot++)
        {
            if (!known[kind][slot].known)
            {
                return false;
            }
        }
    }
    return true;
}


bool pic_store_get(PicFileKind kind, uint8_t slot, PicStoredFile *file)
{
    uint32_t base = pic_store_slot_offset(kind, slot);
    uint32_t crc;
    Known *entry = known_of(kind, slot);

    memset(file, 0, sizeof(*file));
    file->kind = kind;
    file->slot = slot;
    if (flash != NULL && entry != NULL && entry->known)
    {
        file->valid = entry->valid;
        file->header = entry->header;
        return entry->valid;
    }
    if (flash == NULL || entry == NULL || !read_header(kind, slot, &file->header) ||
        !scan(base + PIC_FILE_HEADER_BYTES, 3U * file->header.length, &crc, NULL) ||
        crc != file->header.crc32)
    {
        memset(&file->header, 0, sizeof(file->header));
        if (flash != NULL && entry != NULL)
        {
            entry->known = true;
            entry->valid = false;
        }
        return false;
    }
    file->valid = true;
    entry->known = true;
    entry->valid = true;
    entry->header = file->header;
    return true;
}


bool pic_store_find(PicFileKind kind, uint32_t version, const uint8_t sha256[SHA256_BYTES],
                    PicStoredFile *file)
{
    uint8_t slot;

    for (slot = 0; slot < PIC_STORE_SLOTS; slot++)
    {
        Sha256 sha;
        uint32_t crc;
        Known *entry = known_of(kind, slot);

        if (!pic_store_get(kind, slot, file) || file->header.version != version)
        {
            continue;
        }
        if (!entry->have_sha)
        {
            sha256_start(&sha);
            if (!scan(pic_store_slot_offset(kind, slot), pic_file_bytes(&file->header), &crc,
                      &sha))
            {
                continue;
            }
            sha256_finish(&sha, entry->sha256);
            entry->have_sha = true;
        }
        if (memcmp(entry->sha256, sha256, SHA256_BYTES) == 0)
        {
            return true;
        }
    }
    memset(file, 0, sizeof(*file));
    return false;
}


bool pic_store_pick(PicFileKind kind, uint32_t prefer, PicStoredFile *file)
{
    PicStoredFile files[PIC_STORE_SLOTS];
    int best = -1;
    uint8_t slot;

    for (slot = 0; slot < PIC_STORE_SLOTS; slot++)
    {
        if (!pic_store_get(kind, slot, &files[slot]))
        {
            continue;
        }
        if (prefer != 0U && files[slot].header.version == prefer)
        {
            best = slot;
            break;
        }
        if (best < 0 || files[slot].header.version > files[best].header.version)
        {
            best = slot;
        }
    }
    if (best < 0)
    {
        memset(file, 0, sizeof(*file));
        return false;
    }
    *file = files[best];
    return true;
}


bool pic_store_erase(PicFileKind kind, uint8_t slot)
{
    if (flash == NULL || slot >= PIC_STORE_SLOTS)
    {
        return false;
    }
    forget(kind, slot);
    return flash->erase(pic_store_slot_offset(kind, slot), PIC_STORE_SECTOR);
}


uint8_t pic_store_choose(PicFileKind kind, uint32_t running)
{
    PicStoredFile files[PIC_STORE_SLOTS];
    uint8_t slot;

    for (slot = 0; slot < PIC_STORE_SLOTS; slot++)
    {
        (void)pic_store_get(kind, slot, &files[slot]);
    }
    for (slot = 0; slot < PIC_STORE_SLOTS; slot++)
    {
        if (!files[slot].valid)
        {
            return slot;
        }
    }
    if (running != 0U)
    {
        if (files[0].header.version == running && files[1].header.version != running)
        {
            return 1;
        }
        if (files[1].header.version == running && files[0].header.version != running)
        {
            return 0;
        }
    }
    return files[0].header.version < files[1].header.version ? 0 : 1;
}


PicStoreResult pic_store_begin(PicStoreWriter *writer, PicFileKind kind, uint8_t slot,
                               uint32_t bytes)
{
    memset(writer, 0, sizeof(*writer));
    writer->kind = kind;
    writer->slot = slot;
    writer->expected = bytes;
    sha256_start(&writer->sha);
    forget(kind, slot);
    if (flash == NULL)
    {
        return writer->result = PIC_STORE_NO_PARTITION;
    }
    if (slot >= PIC_STORE_SLOTS || bytes <= PIC_FILE_HEADER_BYTES ||
        bytes > pic_store_slot_size(kind))
    {
        return writer->result = PIC_STORE_TOO_BIG;
    }
    if (!flash->erase(pic_store_slot_offset(kind, slot), PIC_STORE_SECTOR))
    {
        return writer->result = PIC_STORE_FLASH;
    }
    writer->erased = PIC_STORE_SECTOR;
    return writer->result = PIC_STORE_OK;
}


PicStoreResult pic_store_write(PicStoreWriter *writer, const void *data, uint32_t length)
{
    const uint8_t *bytes = (const uint8_t *)data;
    uint32_t base = pic_store_slot_offset(writer->kind, writer->slot);

    if (writer->result != PIC_STORE_OK)
    {
        return writer->result;
    }
    if (length > writer->expected - writer->received)
    {
        return writer->result = PIC_STORE_TOO_BIG;
    }
    sha256_update(&writer->sha, bytes, length);
    // The header is held back, to be written last.
    while (length != 0U && writer->received < PIC_FILE_HEADER_BYTES)
    {
        writer->header[writer->received++] = *bytes++;
        length--;
    }
    // The sectors these bytes reach, erased first.
    while (length != 0U && writer->erased < writer->received + length)
    {
        if (!flash->erase(base + writer->erased, PIC_STORE_SECTOR))
        {
            return writer->result = PIC_STORE_FLASH;
        }
        writer->erased += PIC_STORE_SECTOR;
    }
    if (length != 0U)
    {
        if (!flash->write(base + writer->received, bytes, length))
        {
            return writer->result = PIC_STORE_FLASH;
        }
        writer->received += length;
        // All written: the image read back here, where the writes are (a
        // download's in the network task), for pic_store_finish().
        if (writer->received == writer->expected)
        {
            if (!scan(base + PIC_FILE_HEADER_BYTES, writer->expected - PIC_FILE_HEADER_BYTES,
                      &writer->written_crc, NULL))
            {
                return writer->result = PIC_STORE_FLASH;
            }
            writer->checked = true;
        }
    }
    return PIC_STORE_OK;
}


PicStoreResult pic_store_finish(PicStoreWriter *writer, const uint8_t sha256[SHA256_BYTES],
                                PicStoredFile *file)
{
    uint8_t digest[SHA256_BYTES];
    uint8_t written[PIC_FILE_HEADER_BYTES];
    PicFileHeader header;
    uint32_t crc;
    uint32_t base = pic_store_slot_offset(writer->kind, writer->slot);

    if (writer->result != PIC_STORE_OK)
    {
        return writer->result;
    }
    if (writer->received != writer->expected)
    {
        return writer->result = PIC_STORE_SHORT;
    }
    sha256_finish(&writer->sha, digest);
    if (memcmp(digest, sha256, SHA256_BYTES) != 0)
    {
        return writer->result = PIC_STORE_SHA256;
    }
    if (!pic_file_parse(writer->header, &header) || header.kind != writer->kind ||
        pic_file_bytes(&header) != writer->expected)
    {
        return writer->result = PIC_STORE_HEADER;
    }
    // The image as the flash holds it, not as it arrived: read back by the
    // last write (pic_store_write), else here.
    if (writer->checked)
    {
        crc = writer->written_crc;
    }
    else if (!scan(base + PIC_FILE_HEADER_BYTES, 3U * header.length, &crc, NULL))
    {
        return writer->result = PIC_STORE_FLASH;
    }
    if (crc != header.crc32)
    {
        return writer->result = PIC_STORE_IMAGE_CRC;
    }
    forget(writer->kind, writer->slot); // known invalid while the header was missing
    memset(file, 0, sizeof(*file));
    if (!flash->write(base, writer->header, PIC_FILE_HEADER_BYTES) ||
        !flash->read(base, written, PIC_FILE_HEADER_BYTES) ||
        memcmp(written, writer->header, PIC_FILE_HEADER_BYTES) != 0)
    {
        return writer->result = PIC_STORE_FLASH;
    }
    file->header = header;
    // The file as it arrived is the file as written: its SHA-256 the one
    // worked out on the way in, its image's CRC just checked.
    file->valid = true;
    file->kind = writer->kind;
    file->slot = writer->slot;
    know(writer->kind, writer->slot, true, &header, digest);
    return PIC_STORE_OK;
}


bool pic_store_read_image(const PicStoredFile *file, uint32_t offset, void *data, uint32_t length)
{
    if (flash == NULL || !file->valid || offset + length > 3U * file->header.length)
    {
        return false;
    }
    return flash->read(pic_store_slot_offset(file->kind, file->slot) + PIC_FILE_HEADER_BYTES +
                           offset,
                       data, length);
}


const char *pic_store_result_name(PicStoreResult result)
{
    static const char *const names[] = {
        "OK",     "no picfw partition", "too big for its slot",           "flash failed",
        "short",  "SHA-256 wrong",      "not a valid file of that kind", "image CRC-32 wrong",
    };

    return (unsigned)result < sizeof(names) / sizeof(names[0]) ? names[result] : "?";
}
