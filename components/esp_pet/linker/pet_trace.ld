/* Descriptions of trace points. They stay in the ELF file, where espet reads
   them, and take no room on the device. Their address is their ID. */
SECTIONS
{
  .pet_trace_meta 0 (INFO) : { KEEP(*(.pet_trace_meta.*)) }
}
ASSERT(SIZEOF(.pet_trace_meta) <= 0x40000, "Too many trace points: their IDs have 16 bits")
