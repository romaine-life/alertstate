//! alertstate in Rust: current alert conditions, kept apart from notification history, in
//! the `at.alerts/v1` format, as the Go package keeps them. The model: the messages and
//! their checks ([`decode`]), the listener's [`State`] and how messages fold into it
//! ([`State::apply_batch`], [`State::reconcile`]), the house's catalog ([`house_catalog`],
//! [`parse_catalog`]) and the listener's object names. The producer's side:
//! [`Publisher::publish`], which keeps current state in its file before sending the latest
//! complete snapshot, then the occurrences that closed. The state files ([`read`], [`save`],
//! [`atomic`], [`read_catalog`]), replaced so a viewer holding one open never stops the
//! listener, and the listener's stop event ([`stop_requested`], [`request_stop`]). Each
//! part is compared with the Go before it lands (ATT-91, ATT-52); the Go package beside it
//! stays until its last Go user has converted.

mod listener;
mod model;
mod publish;
mod storage;

#[cfg(test)]
mod compare;
#[cfg(test)]
mod compare_publish;
#[cfg(test)]
mod tests;
#[cfg(test)]
mod tests_publish;
#[cfg(test)]
mod testserver;

pub use listener::{request_stop, stop_requested};
pub use model::{
    Catalog, Error, Incident, Issue, KEEP_DAYS, MAX_HISTORY, MAX_MESSAGE, Message, SCHEMA, Source,
    SourceSpec, State, decode, house_catalog, house_sources, id, listener_lock, listener_stop,
    new_state, parse_catalog, rank, text,
};
pub use netclient::Cancel;
pub use publish::{Clock, Published, Publisher};
pub use storage::{atomic, read, read_catalog, save};
