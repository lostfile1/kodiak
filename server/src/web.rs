//! The browser client: a small HTTPS server that hands out one page and
//! carries the Kodiak protocol over a WebSocket, so a browser speaks
//! exactly what the other clients speak. Files travel as ordinary web
//! downloads and uploads, opened by the same single-use tickets.
use super::*;
use tokio::io::{BufReader, DuplexStream};

const PAGE: &str = include_str!("../web/index.html");
const SCRIPT: &str = include_str!("../web/app.js");
const STYLE: &str = include_str!("../web/app.css");
const ICON: &str = include_str!("../web/icon.svg");
const MANIFEST: &str = include_str!("../web/manifest.json");

pub async fn start(st: Arc<State>, cfg: &Config) -> Res<()> {
    let (certs, key) = if cfg.web_cert.is_empty() {
        let key = std::fs::read(st.dir.join("key.der"))?;
        (vec![rustls::pki_types::CertificateDer::from(std::fs::read(st.dir.join("cert.der"))?)], rustls::pki_types::PrivateKeyDer::Pkcs8(key.into()))
    } else {
        let read = |p: &str| std::fs::read(p).map_err(|e| format!("{p}: {e}"));
        let certs = rustls_pemfile::certs(&mut read(&cfg.web_cert)?.as_slice()).collect::<Result<Vec<_>, _>>()?;
        let key = rustls_pemfile::private_key(&mut read(&cfg.web_key)?.as_slice())?.ok_or("web_key: no private key in that file")?;
        (certs, key)
    };
    #[allow(deprecated)]
    let mut tls = rustls::ServerConfig::builder_with_provider(Arc::new(rustls::crypto::ring::default_provider()))
        .with_safe_default_protocol_versions()?
        .with_no_client_auth()
        .with_single_cert(certs, key)?;
    tls.alpn_protocols = vec![b"http/1.1".to_vec()];
    let acceptor = TlsAcceptor::from(Arc::new(tls));
    let listener = TcpListener::bind((cfg.bind.as_str(), cfg.web_port)).await.map_err(|e| format!("web_port {}: {e}", cfg.web_port))?;
    println!("kodiakd: browser client on https://{}:{}/", if cfg.bind == "0.0.0.0" { "this-computer" } else { &cfg.bind }, cfg.web_port);
    let live = Arc::new(tokio::sync::Semaphore::new(cfg.max_users * 4 + 16));
    tokio::spawn(async move {
        loop {
            let Ok((tcp, addr)) = listener.accept().await else {
                tokio::time::sleep(Duration::from_millis(50)).await;
                continue;
            };
            let Ok(permit) = live.clone().try_acquire_owned() else { continue };
            let (a, s) = (acceptor.clone(), st.clone());
            tokio::spawn(async move {
                let _ = tcp.set_nodelay(true);
                if let Ok(Ok(tls)) = timeout(Duration::from_secs(10), a.accept(tcp)).await {
                    let _ = connection(tls, addr, s).await;
                }
                drop(permit);
            });
        }
    });
    Ok(())
}

struct Request {
    method: String,
    path: String,
    head: HashMap<String, String>,
}

/// Read a request's head, at most 16 KB of it.
async fn read_request<S: Stream>(r: &mut BufReader<S>) -> Option<Request> {
    let mut raw = Vec::new();
    while !raw.ends_with(b"\r\n\r\n") {
        if raw.len() > 16 * 1024 {
            return None;
        }
        raw.push(r.read_u8().await.ok()?);
    }
    let text = String::from_utf8(raw).ok()?;
    let mut lines = text.split("\r\n");
    let mut first = lines.next()?.split(' ');
    let (method, path) = (first.next()?.to_string(), first.next()?.to_string());
    let head = lines.filter_map(|l| l.split_once(':')).map(|(k, v)| (k.trim().to_lowercase(), v.trim().to_string())).collect();
    Some(Request { method, path, head })
}

/// Nothing may be loaded from anywhere else, and the page cannot be put in a frame.
const GUARD: &str = "X-Content-Type-Options: nosniff\r\nX-Frame-Options: DENY\r\nReferrer-Policy: no-referrer\r\nCross-Origin-Resource-Policy: same-origin\r\nContent-Security-Policy: default-src 'none'; script-src 'self'; style-src 'self'; img-src 'self' blob: data:; connect-src 'self'; manifest-src 'self'; form-action 'none'; base-uri 'none'; frame-ancestors 'none'\r\n";

async fn respond<S: Stream>(s: &mut BufReader<S>, status: &str, kind: &str, body: &[u8]) -> io::Result<()> {
    s.write_all(format!("HTTP/1.1 {status}\r\nContent-Type: {kind}\r\nContent-Length: {}\r\nCache-Control: no-cache\r\n{GUARD}\r\n", body.len()).as_bytes()).await?;
    s.write_all(body).await?;
    s.flush().await
}

async fn connection<S: Stream>(tls: S, addr: SocketAddr, st: Arc<State>) -> Res<()> {
    let mut s = BufReader::new(tls);
    loop {
        let Ok(Some(rq)) = timeout(Duration::from_secs(30), read_request(&mut s)).await else { return Ok(()) };
        let path = rq.path.split('?').next().unwrap_or("").to_string();
        match (rq.method.as_str(), path.as_str()) {
            ("GET", "/") => respond(&mut s, "200 OK", "text/html; charset=utf-8", PAGE.as_bytes()).await?,
            ("GET", "/app.js") => respond(&mut s, "200 OK", "text/javascript; charset=utf-8", SCRIPT.as_bytes()).await?,
            ("GET", "/app.css") => respond(&mut s, "200 OK", "text/css; charset=utf-8", STYLE.as_bytes()).await?,
            ("GET", "/icon.svg") => respond(&mut s, "200 OK", "image/svg+xml", ICON.as_bytes()).await?,
            ("GET", "/manifest.json") => respond(&mut s, "200 OK", "application/manifest+json", MANIFEST.as_bytes()).await?,
            ("GET", "/ws") => return socket(s, addr, st, rq).await,
            ("GET", p) if p.starts_with("/get/") => return download(s, st, &p[5..]).await,
            ("POST", p) if p.starts_with("/put/") => return upload(s, st, &p[5..], &rq).await,
            _ => {
                respond(&mut s, "404 Not Found", "text/plain", b"There is nothing here.\n").await?;
                return Ok(());
            }
        }
    }
}

fn base64(b: &[u8]) -> String {
    const T: &[u8] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    b.chunks(3).flat_map(|c| {
        let n = (c[0] as u32) << 16 | (*c.get(1).unwrap_or(&0) as u32) << 8 | *c.get(2).unwrap_or(&0) as u32;
        (0..4).map(move |i| if i <= c.len() { T[(n >> (18 - 6 * i) & 63) as usize] as char } else { '=' })
    }).collect()
}

/// Same site only: a page somewhere else must not use a visitor's browser
/// to reach a server on their own network.
fn same_origin(rq: &Request) -> bool {
    match (rq.head.get("origin"), rq.head.get("host")) {
        (Some(o), Some(h)) => o.strip_prefix("https://") == Some(h.as_str()),
        _ => false,
    }
}

async fn socket<S: Stream>(mut s: BufReader<S>, addr: SocketAddr, st: Arc<State>, rq: Request) -> Res<()> {
    let Some(key) = rq.head.get("sec-websocket-key").filter(|_| same_origin(&rq)) else {
        return Ok(respond(&mut s, "403 Forbidden", "text/plain", b"Not from here.\n").await?);
    };
    let hash = ring::digest::digest(&ring::digest::SHA1_FOR_LEGACY_USE_ONLY, format!("{key}258EAFA5-E914-47DA-95CA-C5AB0DC85B11").as_bytes());
    s.write_all(format!("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: {}\r\n\r\n", base64(hash.as_ref())).as_bytes()).await?;
    s.flush().await?;

    let (inside, ours) = tokio::io::duplex(256 * 1024);
    tokio::spawn(serve(inside, addr, None, st));
    let (mut from_server, mut to_server) = tokio::io::split(ours);
    let (mut rd, wr) = tokio::io::split(s);
    let wr = Arc::new(tokio::sync::Mutex::new(wr));

    let out = wr.clone();
    let pump = tokio::spawn(async move {
        let mut buf = vec![0u8; 32 * 1024];
        while let Ok(n) = from_server.read(&mut buf).await {
            if n == 0 || send_ws(&out, 2, &buf[..n]).await.is_err() {
                break;
            }
        }
        let _ = send_ws(&out, 8, &[]).await;
        let _ = out.lock().await.shutdown().await;
    });
    // From the browser: unwrap the frames and pass the bytes in.
    while let Ok(a) = rd.read_u8().await {
        let Ok(b) = rd.read_u8().await else { break };
        let len = match b & 127 {
            126 => rd.read_u16().await.map(|n| n as u64),
            127 => rd.read_u64().await,
            n => Ok(n as u64),
        };
        let Ok(len) = len else { break };
        if b & 128 == 0 || a & 0x70 != 0 || len > MAX_INBOUND_FRAME as u64 + 4096 {
            break; // browsers always mask what they send
        }
        let mut mask = [0u8; 4];
        let mut data = vec![0u8; len as usize];
        if rd.read_exact(&mut mask).await.is_err() || rd.read_exact(&mut data).await.is_err() {
            break;
        }
        for (i, x) in data.iter_mut().enumerate() {
            *x ^= mask[i & 3];
        }
        match a & 15 {
            0 | 2 => {
                if to_server.write_all(&data).await.is_err() {
                    break;
                }
            }
            9 => {
                if send_ws(&wr, 10, &data).await.is_err() {
                    break;
                }
            }
            10 => {}
            _ => break,
        }
    }
    let _ = to_server.shutdown().await;
    let _ = timeout(Duration::from_secs(5), pump).await;
    Ok(())
}

async fn send_ws<W: AsyncWrite + Unpin>(w: &tokio::sync::Mutex<W>, op: u8, data: &[u8]) -> io::Result<()> {
    let mut f = vec![0x80 | op];
    match data.len() {
        n if n < 126 => f.push(n as u8),
        n if n < 65536 => {
            f.push(126);
            f.extend_from_slice(&(n as u16).to_be_bytes());
        }
        n => {
            f.push(127);
            f.extend_from_slice(&(n as u64).to_be_bytes());
        }
    }
    f.extend_from_slice(data);
    let mut w = w.lock().await;
    w.write_all(&f).await?;
    w.flush().await
}

/// The ticket in a "/get/TICKET" or "/put/TICKET" address, if it is good:
/// starts the ordinary transfer and returns our end of it.
async fn ticket(st: &Arc<State>, text: &str, upload: bool) -> Option<(DuplexStream, u64, String)> {
    let token: Vec<u8> = (0..text.len() / 2).filter_map(|i| u8::from_str_radix(text.get(i * 2..i * 2 + 2)?, 16).ok()).collect();
    let token: [u8; 16] = token.try_into().ok()?;
    let (left, name) = {
        let g = st.inner.lock().unwrap();
        let x = g.xfers.get(&token).filter(|x| x.expires > Instant::now() && matches!(x.kind, XferKind::Upload { .. }) == upload)?;
        (x.size - x.offset, x.path.file_name()?.to_string_lossy().into_owned())
    };
    let (inside, mut ours) = tokio::io::duplex(256 * 1024);
    let st = st.clone();
    tokio::spawn(async move {
        if let Err(e) = transfer(inside, st, Msg::new(T_XFER, 1).bytes(F_TOKEN, token.to_vec())).await {
            eprintln!("kodiakd: a browser transfer ended: {e}");
        }
    });
    let reply = read_frame(&mut ours).await.ok()?;
    (reply.ty == T_XFER | T_OK).then_some((ours, left, name))
}

async fn download<S: Stream>(mut s: BufReader<S>, st: Arc<State>, text: &str) -> Res<()> {
    let Some((ours, size, name)) = ticket(&st, text, false).await else {
        return Ok(respond(&mut s, "410 Gone", "text/plain", b"That download link has been used or is too old. Click the file again.\n").await?);
    };
    // Always as a file to save, never as something for the browser to show or run.
    let quoted: String = name.bytes().map(|b| if b.is_ascii_alphanumeric() || b"-_.".contains(&b) { (b as char).to_string() } else { format!("%{b:02X}") }).collect();
    s.write_all(format!("HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: {size}\r\nContent-Disposition: attachment; filename*=UTF-8''{quoted}\r\nCache-Control: no-store\r\nConnection: close\r\n{GUARD}\r\n").as_bytes()).await?;
    tokio::io::copy(&mut ours.take(size), &mut s).await?;
    s.flush().await?;
    s.shutdown().await?;
    Ok(())
}

async fn upload<S: Stream>(mut s: BufReader<S>, st: Arc<State>, text: &str, rq: &Request) -> Res<()> {
    let len = rq.head.get("content-length").and_then(|n| n.parse::<u64>().ok());
    if !same_origin(rq) {
        return Ok(respond(&mut s, "403 Forbidden", "text/plain", b"Not from here.\n").await?);
    }
    let Some((mut ours, size, _)) = ticket(&st, text, true).await else {
        return Ok(respond(&mut s, "410 Gone", "text/plain", b"That upload ticket has been used or is too old.\n").await?);
    };
    if len != Some(size) {
        return Ok(respond(&mut s, "400 Bad Request", "text/plain", b"The size does not match.\n").await?);
    }
    let mut buf = vec![0u8; 32 * 1024];
    let mut left = size;
    while left > 0 {
        let want = left.min(buf.len() as u64) as usize;
        let n = timeout(Duration::from_secs(120), s.read(&mut buf[..want])).await??;
        if n == 0 {
            return Ok(());
        }
        ours.write_all(&buf[..n]).await?;
        left -= n as u64;
    }
    let end = read_frame(&mut ours).await?;
    let (status, text) = if end.ty == T_ERROR { ("409 Conflict", end.get_str(F_TEXT).unwrap_or("").to_string()) } else { ("200 OK", "ok".into()) };
    respond(&mut s, status, "text/plain; charset=utf-8", text.as_bytes()).await?;
    s.shutdown().await?;
    Ok(())
}
