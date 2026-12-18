# Mass storage: SCSI commands

The SCSI commands `pico_usb_msc` answers, over Bulk-Only Transport, for
its one logical unit. Implemented in `lib_pico_usb/msc/usb_msc.c`; the
transport is described in [DESIGN.md](DESIGN.md#mass-storage) and the API
in [USING.md](USING.md#14-mass-storage). Abbreviations (CDB, FUA, ASC, VPD
...) are in the [glossary](GLOSSARY.md#mass-storage).

## Commands

| Opcode | Command | Behaviour |
|---|---|---|
| 00h | TEST UNIT READY | Passes with a medium present; otherwise fails with "medium not present", or with UNIT ATTENTION once after an insert |
| 03h | REQUEST SENSE | 18 bytes, fixed format: key, ASC, ASCQ of the last failure; then cleared |
| 12h | INQUIRY | Standard data: direct-access device, removable bit (unless `fixed`), SPC-2, vendor / product / revision from `usb_msc_config_t`. VPD pages 00h (supported pages) and 80h (unit serial number, when `serial` is set) |
| 1Ah, 5Ah | MODE SENSE (6), (10) | Header with the write-protect bit, plus the caching page (08h, or 3Fh for all). WCE is set for a write-back medium, such as the flash disk. Saved values (PC = 3) and other pages fail |
| 1Bh | START STOP UNIT | LoEj without Start: write back, then eject. LoEj with Start: load again, undoing only the host's own eject. Stop without LoEj: write back |
| 1Eh | PREVENT ALLOW MEDIUM REMOVAL | Recorded; while removal is prevented, a host eject fails with "medium removal prevented" |
| 23h | READ FORMAT CAPACITIES | Block count and 512-byte block size, formatted media; no media when there is none. Windows asks for it |
| 25h | READ CAPACITY (10) | Last LBA and the 512-byte block size |
| 28h | READ (10) | Blocks to the host a packet at a time, from the cache or from flash |
| 2Ah | WRITE (10) | Blocks into the medium; with FUA, written back before the status |
| 2Fh | VERIFY (10) | Range check only; BYTCHK fails |
| 35h | SYNCHRONIZE CACHE (10) | Status held until the cache is written back; fails with a write error if that failed |
| other | | Fails with "invalid command" |

## Common rules

* **Failure.** A failed command gives CSW status 1 and leaves sense data
  for REQUEST SENSE. Any data the host expected is refused by halting the
  data endpoint, and the CSW residue reports what was not moved.
* **Medium change.** After `usb_msc_insert()`, the next command other than
  INQUIRY or REQUEST SENSE fails once with UNIT ATTENTION, so that the host
  reads the medium again. Removal is reported as "medium not present", not
  as UNIT ATTENTION.
* **Lost write-back.** A cached sector that fails to write back on a
  sector switch or the idle write-back makes the next command other than
  INQUIRY or REQUEST SENSE fail once with MEDIUM ERROR, WRITE ERROR
  (03/0C/00). One found by SYNCHRONIZE CACHE, FUA or eject fails that
  command instead.
* **Ranges.** READ, WRITE and VERIFY check the range before any data
  moves: past the end, "LBA out of range". WRITE to a read-only medium,
  "write protected".
* **Write protect.** `usb_msc_set_read_only()`: the write-protect bit in
  MODE SENSE, WRITE failing with DATA PROTECT before any data moves, and
  UNIT ATTENTION when it changes so that the host reads MODE SENSE again.
  No SCSI command sets it from the host.
* **Orderly disconnect.** From `usb_device_orderly_disconnect()` (and
  `usb_device_reboot()`) until the pull-up drops, commands that need the
  medium - TEST UNIT READY, READ CAPACITY, READ, WRITE, VERIFY - fail with
  "medium not present". INQUIRY, REQUEST SENSE and MODE SENSE still answer.
* **Logical units.** One, LUN 0; GET_MAX_LUN returns 0. A CBW for another
  LUN fails with "LUN not supported".

## Sense data

| Key / ASC / ASCQ | Meaning |
|---|---|
| 02 / 3A / 00 | Medium not present |
| 03 / 0C / 00 | Write error |
| 03 / 11 / 00 | Unrecovered read error |
| 05 / 20 / 00 | Invalid command operation code |
| 05 / 21 / 00 | LBA out of range |
| 05 / 24 / 00 | Invalid field in CDB |
| 05 / 25 / 00 | Logical unit not supported |
| 05 / 39 / 00 | Saving parameters not supported |
| 05 / 53 / 02 | Medium removal prevented |
| 06 / 28 / 00 | Not ready to ready change, medium may have changed (UNIT ATTENTION) |
| 07 / 27 / 00 | Write protected |

## Not implemented

READ / WRITE (12) and (16), READ CAPACITY (16) (needed only above 2 TB),
MODE SELECT, VERIFY with BYTCHK, and more than one logical unit.
