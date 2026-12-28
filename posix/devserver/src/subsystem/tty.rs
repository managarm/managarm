//! The tty class subsystem: a tty0 device with POSIX-backed VT state.
//!
//! systemd-logind reads /sys/class/tty/tty0/active to track the foreground
//! VT; the /dev/tty* nodes themselves stay in posix.

use std::sync::Arc;

use anyhow::{Context, Result, bail};
use async_trait::async_trait;
use hel::Handle;
use managarm::fs::server::{Error, OpenedFile};

use crate::device::{DevNode, DevNodeSpec, DeviceSpec, Membership, Model, NodeType, Parent};
use crate::proto;
use crate::sysfs::Attribute;

const TTY_MAJOR: i32 = 4;
const TTY0_MINOR: i32 = 0;

struct ActiveVt {
    events_lane: Arc<Handle>,
}

impl ActiveVt {
    async fn open_in_posix(&self) -> Result<OpenedFile> {
        let head = bragi::head_to_bytes(&proto::OpenActiveVtRequest::new())?;
        let rights = hel_sys::kHelRightInvoke | hel_sys::kHelRightManage;
        let (offer, (send, response, control, passthrough)) = hel::submit_async(
            &self.events_lane,
            hel::Offer::new((
                hel::SendBuffer::new(&head),
                hel::ReceiveInline,
                hel::PullDescriptor::new(rights),
                hel::PullDescriptor::new(rights),
            )),
        )
        .await?;
        offer?;
        send?;
        let response: proto::GenericResponse = bragi::head_from_bytes(&response?)?;
        if response.error() != proto::Errors::Success {
            bail!("POSIX rejected the active VT open");
        }
        Ok(OpenedFile::Passthrough {
            control: control?.context("missing active VT control lane")?,
            passthrough: passthrough?.context("missing active VT passthrough lane")?,
            pollable: true,
        })
    }
}

#[async_trait(?Send)]
impl Attribute for ActiveVt {
    async fn open(&self) -> Result<Option<OpenedFile>, Error> {
        self.open_in_posix().await.map(Some).map_err(|e| {
            eprintln!("devserver: could not open the active VT attribute: {e:#}");
            Error::IoError
        })
    }
}

pub async fn run(model: Arc<Model>) -> Result<()> {
    let spec = DeviceSpec::new("tty0", Parent::None, Membership::class("tty"))
        .devnode(DevNodeSpec::Foreign(DevNode {
            path: "tty0".to_string(),
            node_type: NodeType::Char,
            major: TTY_MAJOR,
            minor: TTY0_MINOR,
        }))
        .attr(
            "active",
            Arc::new(ActiveVt {
                events_lane: model.events_lane(),
            }),
        );
    model.create_and_announce(spec).await?.persist();
    Ok(())
}
