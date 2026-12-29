/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * bootvar.efi stands for AuxOS in a virtual machine: it sets the variable AuxBootImage (WVD_BOOT_IMAGE_NAME, include/wvd_ioctl.h) to
 * what is in \EFI\auxboot.bin of the partition that it was started from, and then starts Windows' boot manager from there. Without that
 * file it only starts it. The first four bytes of the file are the attributes, the rest is the value.
 */
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;
typedef struct { u32 a; u16 b, c; u8 d[8]; } guid;
typedef struct { u64 signature; u32 revision, size, crc, reserved; } header;

typedef struct protocol_path { u8 type, subtype, length[2]; } protocol_path;

typedef struct file {
    u64 revision;
    u64 (*open)(struct file *, struct file **, const u16 *, u64 mode, u64 attributes);
    u64 (*close)(struct file *);
    void *remove;
    u64 (*read)(struct file *, u64 *, void *);
} file;

typedef struct { u64 revision; u64 (*open_volume)(void *, file **); } file_system;

typedef struct {
    u32 revision;
    void *parent, *system, *device;
} loaded_image;

typedef struct {
    header h;
    void *tpl[2], *pages[2], *memory_map;
    u64 (*allocate)(u32 kind, u64 size, void **);
    void *free, *event[6], *protocol[3];
    u64 (*handle_protocol)(void *, const guid *, void **);
    void *reserved, *notify, *locate_handle, *locate_path, *install_table;
    u64 (*load_image)(u8 policy, void *parent, void *path, void *source, u64 size, void **);
    u64 (*start_image)(void *, u64 *, void *);
} boot_services;

typedef struct {
    header h;
    void *time[4], *virtual_memory[2], *get_variable, *next_variable;
    u64 (*set_variable)(const u16 *, const guid *, u32 attributes, u64 size, const void *);
} runtime_services;

typedef struct output { void *reset; u64 (*print)(struct output *, const u16 *); } output;

typedef struct {
    header h;
    void *vendor;
    u32 revision;
    void *in_handle, *in, *out_handle;
    output *out;
    void *error_handle, *error;
    runtime_services *runtime;
    boot_services *boot;
} system_table;

static const guid image_guid = { 0x5b1b31a1, 0x9562, 0x11d2, { 0x8e, 0x3f, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } };
static const guid file_system_guid = { 0x964e5b22, 0x6459, 0x11d2, { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } };
static const guid path_guid = { 0x09576e91, 0x6d3f, 0x11d2, { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } };
static const guid vendor = { 0x09ad5526, 0xf0f4, 0x4d99, { 0xb2, 0x3d, 0x9e, 0xcc, 0xcd, 0xbb, 0x23, 0x03 } };
static const u16 manager[] = L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi";

static u8 value[8192], path[2048];

u64 efi_main(void *self, system_table *st)
{
    loaded_image *image;
    file_system *fs = 0;
    file *root = 0, *f;
    u8 *from;
    u64 size = sizeof(value), n = 0, r;
    void *next;

    r = st->boot->handle_protocol(self, &image_guid, (void **)&image);
    if (!r)
        r = st->boot->handle_protocol(image->device, &file_system_guid, (void **)&fs);
    if (!r)
        r = fs->open_volume(fs, &root);
    if (r)
        return r;
    if (!root->open(root, &f, L"\\EFI\\auxboot.bin", 1, 0)) {
        r = f->read(f, &size, value);
        if (!r && size > 4)
            r = st->runtime->set_variable(L"AuxBootImage", &vendor, *(u32 *)value, size - 4, value + 4);
        st->out->print(st->out, r ? L"bootvar: the variable is NOT set\r\n" : L"bootvar: the variable is set\r\n");
        if (r)
            return r;
    }
    /* The path of the partition, and the file on it */
    r = st->boot->handle_protocol(image->device, &path_guid, (void **)&from);
    if (r)
        return r;
    while (from[0] != 0x7f && n + 256 < sizeof(path) - sizeof(manager) - 8) {
        const u32 length = from[2] | from[3] << 8;

        for (u32 i = 0; i < length; i++)
            path[n++] = from[i];
        from += length;
    }
    path[n++] = 4;                      /* media, file path */
    path[n++] = 4;
    path[n++] = (u8)(sizeof(manager) + 4);
    path[n++] = (u8)((sizeof(manager) + 4) >> 8);
    for (u32 i = 0; i < sizeof(manager); i++)
        path[n++] = ((const u8 *)manager)[i];
    path[n++] = 0x7f;
    path[n++] = 0xff;
    path[n++] = 4;
    path[n++] = 0;
    r = st->boot->load_image(0, self, path, 0, 0, &next);
    return r ? r : st->boot->start_image(next, 0, 0);
}
