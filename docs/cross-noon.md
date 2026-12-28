# Sessions That Cross Noon

Therapy that runs through midday — a late morning lie-in, a nap that starts before 12:00 and ends after — is recorded by SomnoTrace as **one continuous session**. The AS10 and AS11 cannot do this: they cut a session at noon and write the two halves to different days.

This is deliberate, and it is why SomnoTrace records the stream itself rather than relying on the machine's own summary.

**Why noon at all?** ResMed's file format organises therapy into noon-to-noon days, so a session that begins before 12:00 belongs to the *previous* date. Sleeping from 23:00 Monday to 07:00 Tuesday is one "Monday" night, which is what you want. A session that crosses the noon boundary is the awkward case that convention creates.

**What you will see**

| Where | How a cross-noon session appears |
| :--- | :--- |
| SomnoTrace dashboard | One session, with its true start and end |
| OSCAR | One session, with its true start and end |
| Exported `BRP`/`PLD`/`EVE`/`CSL` EDFs | One recording, not split |

OSCAR takes a session's extent from the recording files themselves, not from the `MaskOn`/`MaskOff` pairs in `STR.edf` — those pairs only group files into sessions and mark a day as having usable data. So a session running 06:00–13:00 displays as one seven-hour session.

**The machine's own noon.** At 12:00:00 on its own clock the AirSense 11 reports the mask off, and on again 5 to 9 seconds later, while therapy keeps running. SomnoTrace does not treat this as a break. A real break of more than 30 seconds at noon still is one.

The machine's noon can be at another local time, for example when you travel and leave its clock on home time. SomnoTrace saves the machine's UTC offset with each recording and uses that. Recordings made before v4.0.3 don't have it. They stay split into two files at the machine's noon.

Versions from v4.0.0-rc3 up to the one that introduced this rule exported such a session as two files, cut at the machine's noon. Older versions left out the part after it. If you recreate such a night with **Recreate EDFs from Sessions**, the old second set stays on a network share. To avoid counting that part twice, let the night upload to an empty folder. Or delete the old second set, but only if it starts within a minute of the machine's noon and the new first file runs past its end. A second set that starts at any other time is a real break: keep it.

**The boundary detail, for anyone reading the STR file**

`MaskOn`/`MaskOff` are minutes from noon and the format declares a maximum of 1440. A cross-noon session produces a window that runs past that. SomnoTrace **clamps** such a window to `[0, 1440]` rather than discarding it, so the day keeps a valid STR record — and therefore its settings: mode, pressures, EPR, and the day's statistics. A dropped record would leave the night importable but with none of that attached.

The machine also lists the part after noon under the next day. SomnoTrace leaves that window out when a file it exported for the day before already contains it, so the time is not counted twice. The other values in `STR.edf`, such as the duration, stay per machine day.

**Limits of the above.** OSCAR's behaviour here is read from its source (`resmed_loader.cpp`), not measured against a running copy. SleepHQ's importer is closed, so nothing is claimed for it.
