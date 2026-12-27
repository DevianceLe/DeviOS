/* efi.h -- the few parts of the UEFI specification (2.x) that DeviOS's EFI loader uses. */
#ifndef DV_EFI_H
#define DV_EFI_H
#include <stdint.h>
#include <stddef.h>

#define EFIAPI __attribute__((ms_abi))
typedef uint64_t efi_status;
typedef void *efi_handle;
typedef uint16_t char16;

#define EFI_ERR(n)              (0x8000000000000000ull | (n))
#define EFI_LOAD_ERROR          EFI_ERR(1)
#define EFI_BUFFER_TOO_SMALL    EFI_ERR(5)

struct efi_guid { uint32_t a; uint16_t b, c; uint8_t d[8]; };
struct efi_table_header { uint64_t signature; uint32_t revision, header_size, crc32, reserved; };

struct efi_text_out {
    void *reset;
    efi_status (EFIAPI *output_string)(struct efi_text_out *, const char16 *);
    void *test_string, *query_mode, *set_mode, *set_attribute, *clear_screen, *set_cursor, *enable_cursor, *mode;
};

/* memory types (EFI_MEMORY_DESCRIPTOR.type) */
enum { EFI_MT_RESERVED, EFI_MT_LOADER_CODE, EFI_MT_LOADER_DATA, EFI_MT_BS_CODE, EFI_MT_BS_DATA, EFI_MT_RT_CODE,
       EFI_MT_RT_DATA, EFI_MT_CONVENTIONAL, EFI_MT_UNUSABLE, EFI_MT_ACPI_RECLAIM, EFI_MT_ACPI_NVS };
struct efi_mem_desc { uint32_t type, pad; uint64_t phys, virt, pages, attr; };

enum { EFI_ALLOC_ANY, EFI_ALLOC_MAX_ADDRESS, EFI_ALLOC_ADDRESS };
enum { EFI_LOCATE_BY_PROTOCOL = 2 };

struct efi_boot_services {
    struct efi_table_header hdr;
    void *raise_tpl, *restore_tpl;
    efi_status (EFIAPI *allocate_pages)(uint32_t how, uint32_t type, uint64_t pages, uint64_t *addr);
    efi_status (EFIAPI *free_pages)(uint64_t addr, uint64_t pages);
    efi_status (EFIAPI *get_memory_map)(uint64_t *size, void *map, uint64_t *key, uint64_t *desc_size, uint32_t *ver);
    void *allocate_pool, *free_pool;
    void *create_event, *set_timer, *wait_for_event, *signal_event, *close_event, *check_event;
    void *install_protocol, *reinstall_protocol, *uninstall_protocol;
    efi_status (EFIAPI *handle_protocol)(efi_handle, const struct efi_guid *, void **);
    void *reserved, *register_protocol_notify;
    efi_status (EFIAPI *locate_handle)(uint32_t how, const struct efi_guid *, void *key, uint64_t *size, efi_handle *);
    void *locate_device_path, *install_configuration_table;
    efi_status (EFIAPI *load_image)(uint8_t boot_policy, efi_handle parent, const void *path, void *src, uint64_t size, efi_handle *out);
    efi_status (EFIAPI *start_image)(efi_handle, uint64_t *exit_size, char16 **exit_data);
    void *exit, *unload_image;
    efi_status (EFIAPI *exit_boot_services)(efi_handle, uint64_t key);
    void *get_next_monotonic_count;
    efi_status (EFIAPI *stall)(uint64_t us);
    efi_status (EFIAPI *set_watchdog_timer)(uint64_t s, uint64_t code, uint64_t size, char16 *data);
    efi_status (EFIAPI *connect_controller)(efi_handle, efi_handle *drivers, void *path, uint8_t recursive);
    void *disconnect_controller, *open_protocol, *close_protocol, *open_protocol_information;
    void *protocols_per_handle, *locate_handle_buffer;
    efi_status (EFIAPI *locate_protocol)(const struct efi_guid *, void *reg, void **);
};

struct efi_time { uint16_t year; uint8_t month, day, hour, minute, second, pad1; uint32_t nanosecond; int16_t zone; uint8_t daylight, pad2; };
struct efi_runtime_services {
    struct efi_table_header hdr;
    efi_status (EFIAPI *get_time)(struct efi_time *, void *caps);
    void *set_time, *get_wakeup_time, *set_wakeup_time, *set_virtual_address_map, *convert_pointer;
    efi_status (EFIAPI *get_variable)(const char16 *name, const struct efi_guid *vendor, uint32_t *attr, uint64_t *size, void *data);
};

struct efi_config_table { struct efi_guid guid; void *table; };
struct efi_system_table {
    struct efi_table_header hdr;
    char16 *vendor;
    uint32_t revision, pad;
    efi_handle con_in_h; void *con_in;
    efi_handle con_out_h; struct efi_text_out *con_out;
    efi_handle std_err_h; struct efi_text_out *std_err;
    struct efi_runtime_services *runtime;
    struct efi_boot_services *bs;
    uint64_t ntables;
    struct efi_config_table *tables;
};

struct efi_loaded_image {
    uint32_t revision, pad;
    efi_handle parent;
    struct efi_system_table *st;
    efi_handle device;
    void *file_path, *reserved;
    uint32_t options_size, pad2;
    const char16 *options;
    void *base;
    uint64_t size;
};

struct efi_block_media {
    uint32_t id;
    uint8_t removable, present, logical_partition, read_only, write_caching, pad[3];
    uint32_t block_size, io_align;
    uint64_t last_block;
};
struct efi_block_io {
    uint64_t revision;
    struct efi_block_media *media;
    void *reset;
    efi_status (EFIAPI *read)(struct efi_block_io *, uint32_t media, uint64_t lba, uint64_t bytes, void *);
    efi_status (EFIAPI *write)(struct efi_block_io *, uint32_t media, uint64_t lba, uint64_t bytes, const void *);
    efi_status (EFIAPI *flush)(struct efi_block_io *);
};

struct efi_pci_io {
    void *poll_mem, *poll_io, *mem_read, *mem_write, *io_read, *io_write;
    efi_status (EFIAPI *cfg_read)(struct efi_pci_io *, uint32_t width, uint32_t off, uint64_t n, void *);    /* width 2: dwords */
};

struct efi_gop_info { uint32_t version, width, height, format, mask[4], scan_line; };    /* format 1: 0x00RRGGBB dwords */
struct efi_gop_mode { uint32_t max, mode; struct efi_gop_info *info; uint64_t info_size, fb_base, fb_size; };
struct efi_gop {
    efi_status (EFIAPI *query)(struct efi_gop *, uint32_t mode, uint64_t *size, struct efi_gop_info **);
    efi_status (EFIAPI *set)(struct efi_gop *, uint32_t mode);
    void *blt;
    struct efi_gop_mode *mode;
};

struct efi_file {
    uint64_t revision;
    efi_status (EFIAPI *open)(struct efi_file *, struct efi_file **, const char16 *name, uint64_t mode, uint64_t attr);     /* mode 1: reading */
    efi_status (EFIAPI *close)(struct efi_file *);
    efi_status (EFIAPI *del)(struct efi_file *);                            /* closes it too */
    efi_status (EFIAPI *read)(struct efi_file *, uint64_t *size, void *);
    efi_status (EFIAPI *write)(struct efi_file *, uint64_t *size, const void *);
    efi_status (EFIAPI *get_position)(struct efi_file *, uint64_t *);
    efi_status (EFIAPI *set_position)(struct efi_file *, uint64_t);         /* all ones: the end */
    void *get_info, *set_info;
    efi_status (EFIAPI *flush)(struct efi_file *);
};
struct efi_simple_fs { uint64_t revision; efi_status (EFIAPI *open_volume)(struct efi_simple_fs *, struct efi_file **); };

#define GUID_LOADED_IMAGE { 0x5B1B31A1, 0x9562, 0x11D2, { 0x8E, 0x3F, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B } }
#define GUID_BLOCK_IO     { 0x964E5B21, 0x6459, 0x11D2, { 0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B } }
#define GUID_SIMPLE_FS    { 0x964E5B22, 0x6459, 0x11D2, { 0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B } }
#define GUID_PCI_IO       { 0x4CF5B200, 0x68B8, 0x4CA5, { 0x9E, 0xEC, 0xB2, 0x3E, 0x3F, 0x50, 0x02, 0x9A } }
#define GUID_DEVICE_PATH  { 0x09576E91, 0x6D3F, 0x11D2, { 0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B } }
#define GUID_GOP          { 0x9042A9DE, 0x23DC, 0x4A38, { 0x96, 0xFB, 0x7A, 0xDE, 0xD0, 0x80, 0x51, 0x6A } }
#define GUID_ACPI20       { 0x8868E871, 0xE4F1, 0x11D3, { 0xBC, 0x22, 0x00, 0x80, 0xC7, 0x3C, 0x88, 0x81 } }
#define GUID_GLOBAL_VAR   { 0x8BE4DF61, 0x93CA, 0x11D2, { 0xAA, 0x0D, 0x00, 0xE0, 0x98, 0x03, 0x2B, 0x8C } }
#define GUID_ACPI10       { 0xEB9D2D30, 0x2D88, 0x11D3, { 0x9A, 0x16, 0x00, 0x90, 0x27, 0x3F, 0xC1, 0x4D } }
#endif
