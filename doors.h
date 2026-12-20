// ix/alertstate's doors (kb ix-doors-declared-in-c-generated-at-build; ix/decl's decl_doors.h): what it reaches
// outside ix, which is nothing, and what it keeps. The build makes the only code that calls it (<alertstate_doors.h>),
// and ix.exe says it in its record.
#define ALERTSTATE_DOORS(IN, OUT, KEEPS)                                                                           \
    KEEPS(state, disk, "each source's current conditions, and those closed not yet put, kept in its file before "  \
                       "anything is put")
