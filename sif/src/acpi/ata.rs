//! Publishes the legacy ATA controllers of the ACPI namespace.
//!
//! Firmware usually only describes controllers here that are not PCI functions.

use std::ffi::CStr;

use anyhow::Result;

use crate::acpi::object::publish_devices;

const ACPI_HID_ATA: &[&CStr] = &[c"PNP0600"];

pub async fn publish() -> Result<()> {
    publish_devices(ACPI_HID_ATA).await
}
