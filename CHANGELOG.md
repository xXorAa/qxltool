# Changelog

## Unreleased

- Added `config` to list and save QJUMP CONFIG level 01 and 02 settings
  in files on WIN and QubIDE images.

- Ported the remaining WIN commands to QubIDE, including directory
  creation and removal, file deletion, ZIP extraction, cloning, partition
  initialization, and access-mode changes. QubIDE imports can replace
  existing files.

- The `-c` option accepts semicolon-separated commands in one session.

- WIN and QubIDE now share a command prompt, command parser, and `-c` syntax.
  The `help` command lists the commands available for the selected format.
- QubIDE sessions support `close` and `open IMAGE#PARTITION` to switch
  partitions, plus `format IMAGE SIZE_MIB LABEL` to create an image from
  the prompt.
- Regression tests cover shared command workflows, QubIDE image formatting,
  and independent file access across native and word-swapped partitions.
