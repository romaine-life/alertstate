//! alertstate in Rust: current alert conditions, kept apart from notification history, in
//! the `at.alerts/v1` format, as the Go package keeps them. This part is the model: the
//! messages and their checks ([`decode`]), the listener's [`State`] and how messages fold
//! into it ([`State::apply_batch`], [`State::reconcile`]), the house's catalog
//! ([`house_catalog`], [`parse_catalog`]) and the listener's object names. The publisher and
//! the state files come next, each part compared with the Go before it lands (ATT-91,
//! ATT-52); the Go package beside it stays until its last Go user has converted.

mod model;

#[cfg(test)]
mod compare;
#[cfg(test)]
mod tests;

pub use model::{
    Catalog, Error, Incident, Issue, KEEP_DAYS, MAX_HISTORY, MAX_MESSAGE, Message, SCHEMA, Source,
    SourceSpec, State, decode, house_catalog, house_sources, id, listener_lock, listener_stop,
    new_state, parse_catalog, rank, text,
};
