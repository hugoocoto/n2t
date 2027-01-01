use anyhow::Result;
use iroh::{
    Endpoint,
    endpoint::{RecvStream, SendStream, presets},
};
use iroh_mdns_address_lookup::MdnsAddressLookup;
use std::time::Duration;
use tokio::io::{self, AsyncRead, AsyncWrite};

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
    mut local: impl AsyncRead + AsyncWrite + Unpin,
    send: SendStream,
    recv: RecvStream,
) -> Result<()> {
    let mut stream = io::join(recv, send);
    io::copy_bidirectional(&mut local, &mut stream).await?;
    // Keep the connection alive until the peer acknowledges the final bytes.
    tokio::time::timeout(Duration::from_secs(10), stream.into_inner().1.stopped()).await??;
    Ok(())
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
