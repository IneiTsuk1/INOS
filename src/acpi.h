#pragma once
#include <stdint.h>

/* Every ACPI table starts with this header (step 37). */
struct __attribute__((packed)) acpi_header {
    char signature[4];          /* "APIC" for the MADT, "XSDT", ...    */
    uint32_t length;            /* the whole table, header included    */
    uint8_t revision;
    uint8_t checksum;           /* all bytes of the table add up to 0  */
    char oem_id[6];
    char oem_table_id[8];
    uint32_t oem_revision;
    uint32_t creator_id;
    uint32_t creator_revision;
};

/* Find the ACPI table with this 4-letter signature, or NULL. The table
   is mapped, so it can be read through the returned pointer. */
const struct acpi_header *acpi_find_table(const char *signature);
