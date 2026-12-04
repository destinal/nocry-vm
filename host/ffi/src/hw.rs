//! The window's Hardware page: a printer's machine file (printers from parts), its changes, and
//! printer.cfg made to follow it (scribbler_core::hw::config).

use super::{guarded, text};
use scribbler_core::hw;
use scribbler_core::machine::Machine;
use std::ffi::c_char;

#[no_mangle]
pub unsafe extern "C" fn nvm_hw_view_json(id: *const c_char) -> *mut c_char {
    let id = text(id);
    guarded(move || hw::config::view(&Machine::open(&id)?))
}

#[no_mangle]
pub unsafe extern "C" fn nvm_hw_change_json(id: *const c_char, op: *const c_char) -> *mut c_char {
    let (id, op) = (text(id), text(op));
    guarded(move || {
        let op: serde_json::Value = serde_json::from_str(&op)?;
        hw::config::change(&mut Machine::open(&id)?, &op)
    })
}

#[no_mangle]
pub unsafe extern "C" fn nvm_hw_config_json(id: *const c_char, what: *const c_char) -> *mut c_char {
    let (id, what) = (text(id), text(what));
    guarded(move || hw::config::action(&Machine::open(&id)?, &what))
}
