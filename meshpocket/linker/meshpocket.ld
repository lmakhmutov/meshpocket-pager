/* The Adafruit core's nrf52840_s140_v6.ld with the first 64 bytes of app RAM
 * set aside as NOINIT for the reset record in src/main.cpp. The C startup
 * copies .data up to __bss_start__ and clears .bss, so the record cannot live
 * in either; this region is outside both.
 * NOTE: assumes the UF2 bootloader leaves 0x20006000-0x2000603F alone (its
 * own RAM starts higher). If it does not, the record's check word fails and
 * the diagnostics screen shows "нет данных". */

SEARCH_DIR(.)
GROUP(-lgcc -lc -lnosys)

MEMORY
{
  FLASH (rx)  : ORIGIN = 0x26000, LENGTH = 0xED000 - 0x26000
  NOINIT (rw) : ORIGIN = 0x20006000, LENGTH = 0x40
  RAM (rwx)   : ORIGIN = 0x20006040, LENGTH = 0x20040000 - 0x20006040
}

/* Before .data: sections placed after it continue from the location counter,
 * which must stay in RAM. */
SECTIONS
{
  .noinit (NOLOAD) :
  {
    KEEP(*(.noinit))
  } > NOINIT
} INSERT BEFORE .data;

SECTIONS
{
  . = ALIGN(4);
  .svc_data :
  {
    PROVIDE(__start_svc_data = .);
    KEEP(*(.svc_data))
    PROVIDE(__stop_svc_data = .);
  } > RAM

  .fs_data :
  {
    PROVIDE(__start_fs_data = .);
    KEEP(*(.fs_data))
    PROVIDE(__stop_fs_data = .);
  } > RAM
} INSERT AFTER .data;

/* From the core's linker directory, added to the search path in platformio.ini. */
INCLUDE "nrf52_common.ld"
