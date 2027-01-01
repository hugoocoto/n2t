use anyhow::Result;
use iroh::{
    Endpoint,
    endpoint::{RecvStream, SendStream, presets},
};
use iroh_mdns_address_lookup::MdnsAddressLookup;
use std::time::Duration;
use tokio::io::{self, AsyncRead, AsyncWrite, AsyncWriteExt};

pub const SSH: &[u8] = b"n2t/ssh/1";
pub const ENROLL: &[u8] = b"n2t/enroll/1";

pub async fn endpoint(key: Option<iroh::SecretKey>) -> Result<Endpoint> {
    let mut builder = Endpoint::builder(presets::N0);
    let advertise = key.is_some();
    if let Some(key) = key {
        builder = builder
            .secret_key(key)
            .alpns(vec![SSH.to_vec(), ENROLL.to_vec()]);
    }
    let endpoint = builder.bind().await?;
    // Networks that block multicast can still use N0 lookup and relays.
    match MdnsAddressLookup::builder()
        .advertise(advertise)
        .build(endpoint.id())
    {
        Ok(mdns) => endpoint.address_lookup()?.add(mdns),
        Err(error) => eprintln!("n2t-iroh: LAN discovery unavailable: {error}"),
    }
    Ok(endpoint)
}

pub async fn forward(
    local: impl AsyncRead + AsyncWrite + Unpin,
    send: SendStream,
    recv: RecvStream,
) -> Result<()> {
    forward_with_timeout(local, send, recv, Duration::from_secs(5)).await
}

pub async fn forward_with_timeout(
    local: impl AsyncRead + AsyncWrite + Unpin,
    mut send: SendStream,
    mut recv: RecvStream,
    drain: Duration,
) -> Result<()> {
    let (mut read, mut write) = io::split(local);
    let eof = tokio::sync::Notify::new();
    let transfer = async {
        tokio::try_join!(
            async {
                io::copy(&mut read, &mut send).await?;
                eof.notify_one();
                send.shutdown().await
            },
            async {
                io::copy(&mut recv, &mut write).await?;
                eof.notify_one();
                write.shutdown().await
            },
        )?;
        send.stopped().await?;
        Ok(())
    };
    tokio::pin!(transfer);
    // Only the first EOF starts the deadline for draining and the final ACK.
    tokio::select! {
        result = &mut transfer => result,
        _ = eof.notified() => tokio::time::timeout(drain, transfer).await?,
    }
}

#[cfg(test)]
pub async fn loopback() -> Result<Endpoint> {
    Ok(Endpoint::builder(presets::Minimal)
        .clear_ip_transports()
        .bind_addr("127.0.0.1:0")?
        .alpns(vec![SSH.to_vec(), ENROLL.to_vec()])
        .bind()
        .await?)
}
