// What the library's files share, and what its tests reach past the header for.
#ifndef ALERTSTATE_INTERNAL_H
#define ALERTSTATE_INTERNAL_H

#include "alertstate.h"

// A str as printf's "%.*s" takes it.
#define ALERTSTATE_S(s) (int)(s).len, (s).ptr

// The C types of the state's maps and the records' lists.
typedef typeof(((struct alertstate_state *)nullptr)->sources.value) alertstate_source_map;
typedef typeof(((struct alertstate_state *)nullptr)->history.value) alertstate_history_map;
typedef typeof(((struct alertstate_state *)nullptr)->local.value) alertstate_issue_map;
typedef typeof(((struct alertstate_message *)nullptr)->issues.value) alertstate_issue_list;
typedef typeof(((struct alertstate_published *)nullptr)->current.value) alertstate_current_list;
typedef typeof(((struct alertstate_published *)nullptr)->pending.value) alertstate_incident_list;

// Each of a decl record's lists is a type of its own, though they hold the same items, so these
// work on any two of them.
// Copies of from's issues, pushed onto to.
#define ALERTSTATE_ISSUES_COPY(from, to)                                                                            \
    do {                                                                                                            \
        for (size_t copy_i_ = 0; copy_i_ < (from).len; copy_i_++) {                                                 \
            alertstate_issue_copy(&(from).items[copy_i_], DECL_PUSH((to), alloc_heap()));                           \
        }                                                                                                           \
    } while (0)
// to as a view of from's items: to owns nothing, so it is never dropped.
#define ALERTSTATE_LIST_BORROW(to, from)                                                                            \
    do {                                                                                                            \
        (to).a = (from).a;                                                                                          \
        (to).items = (from).items;                                                                                  \
        (to).len = (from).len;                                                                                      \
        (to).cap = (from).cap;                                                                                      \
    } while (0)

// key's entry in a decl map (its entries size bytes in key order, each starting with its struct
// buf key), or nullptr when it has none.
void *alertstate_map_find_(const void *items, size_t len, size_t size, str key);
#define ALERTSTATE_MAP_FIND(map, key)                                                                            \
    ((typeof((map).items))alertstate_map_find_((map).items, (map).len, sizeof *(map).items, (key)))

// key's entry in a decl map, made (zeroed but for its key, a copy of key) where it has none;
// *added says which.
[[gnu::returns_nonnull]] void *alertstate_map_entry_(struct allocator **a, void *items, size_t *len, size_t *cap,
                                                     size_t size, size_t align, str key, bool *added);
#define ALERTSTATE_MAP_ENTRY(map, key, added)                                                                    \
    ((typeof((map).items))alertstate_map_entry_(&(map).a, (void *)&(map).items, &(map).len, &(map).cap,          \
                                                sizeof *(map).items, alignof(typeof(*(map).items)), (key), (added)))

// Copies, every string and list its own; *to owns nothing yet.
void alertstate_issue_copy(const struct alertstate_issue *from, struct alertstate_issue *to);
void alertstate_incident_copy(const struct alertstate_incident *from, struct alertstate_incident *to);

// Go's Issue.clean: its text cleaned as alertstate_text cleans it, and a missing severity
// "warning".
void alertstate_issue_clean(struct alertstate_issue *i);

// JSON text as Go's encoder writes its strings: <, >, & and U+2028 and U+2029 escaped (decl's
// writer escapes only what serde_json does). They only stand inside strings, so the whole text is
// gone over. Appended to out.
void alertstate_go_json(str in, struct buf *out);

// v, of the type given, as Go's json.Marshal writes it, appended to out.
void alertstate_marshal(const struct decl_type *type, const void *v, struct buf *out);

// Go's strings.TrimSpace.
str alertstate_trim_space(str s);

#endif
