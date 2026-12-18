// ix/alertstate's doors (kb ix-doors-declared-in-c-generated-at-build; ix/decl's decl_doors.h): what it reaches
// outside ix. The build makes the only code that calls it (<alertstate_doors.h>), and ix.exe says it in its record.
#define ALERTSTATE_DOORS(IN, OUT, KEEPS)                                                                           \
    OUT(ntfy, "https://ntfy.home.romaine.life", DECL_DOOR_BY_TOKEN,                                                \
        "alerts: a source's current conditions, and the ones closed, published to ntfy's alert-state topic, "      \
        "which the alerts listener and Switchyard read; with the ntfy token the PC was given")                     \
    KEEPS(state, disk, "each source's current conditions, kept in its file before anything is sent")
