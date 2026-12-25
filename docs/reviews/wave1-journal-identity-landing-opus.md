# Journal identity follow-up: landing review (v2-t30, v2-5ps)

One round (Opus, not the author) on 86c62063: **LAND**, no BLOCKER or MAJOR.

- **A39, narrow form:** code, header and amendment agree. Bytes 0-39, 56-63 and from 68 on must be equal; mtime, ctime and flags may
  differ, and the newer record's flags hold.
- **chmod after a save:** every condition of the advisor is met. The full read happens only when ctime alone differs and the image
  holds a CRC of the whole content.
- **The reviewer's own model:** 6,206 sessions with 37,289 starts on real files and the real writer, 1,721 of them with a change
  during a read and 885 with a read error: no wrong text, and resolved exactly when it should be. 12,511 saved files were accepted after
  ctime alone had moved. A release left the image byte-identical, or fully repaired once the last step had begun.
- **Planted faults:** 15 of 21 caught by the author's suites, one more by the reviewer's driver, four change nothing a caller can see,
  one is a test gap (closing the source on release at CLOSE).

MINORs in v2-1tf. Not covered, as decided: a file above 4,096 bytes that was never saved, and a chmod around a rotation (v2-0fv.30, v2-1ph).
