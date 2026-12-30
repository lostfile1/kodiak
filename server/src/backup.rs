//! `kodiakd backup` and `kodiakd restore`: the data folder as one .tar.gz.
use super::*;
use flate2::{read::GzDecoder, write::GzEncoder, Compression};

/// Everything a server is made of, apart from the shared files.
const FILES: &[&str] = &["config.toml", "cert.der", "key.der", "accounts.json", "news.json", "history.json", "mail.json", "bans.json", "usage.json", "comments.json", "rooms.json", "invites.json", "server.log"];
const FOLDERS: &[&str] = &["emoji", "sounds"];

pub fn save(dir: &Path, args: &[String]) -> Res<()> {
    let with_files = args.iter().any(|a| a == "--with-files");
    let out = args.iter().find(|a| !a.starts_with("--")).ok_or("usage: kodiakd backup FILE.tar.gz [--with-files]")?;
    if !dir.join("config.toml").exists() {
        return Err(format!("there is no server in {}", dir.display()).into());
    }
    let n = write(dir, Path::new(out), with_files)?;
    println!("kodiakd: saved {n} files to {out}{}", if with_files { "" } else { " (without the shared files; add --with-files for those)" });
    println!("kodiakd: keep it private: it contains the server's key and everyone's password hashes");
    Ok(())
}

/// Writes the archive and says how many files went into it.
pub fn write(dir: &Path, out: &Path, with_files: bool) -> Res<u32> {
    // It holds the server's private key and everyone's password hashes, so
    // only the owner may read it, and an existing file is never replaced.
    let f = std::fs::OpenOptions::new().write(true).create_new(true).mode(0o600).open(out).map_err(|e| format!("{}: {e}", out.display()))?;
    let mut tar = tar::Builder::new(GzEncoder::new(f, Compression::default()));
    tar.follow_symlinks(false);
    let mut n = 0;
    for name in FILES.iter().filter(|n| dir.join(n).is_file()) {
        tar.append_path_with_name(dir.join(name), format!("kodiak/{name}"))?;
        n += 1;
    }
    let mut folders = FOLDERS.to_vec();
    if with_files {
        folders.push("files");
    }
    for name in folders.iter().filter(|n| dir.join(n).is_dir()) {
        n += add_folder(&mut tar, &dir.join(name), &format!("kodiak/{name}"), 0)?;
    }
    tar.into_inner()?.finish()?.sync_all()?;
    Ok(n)
}

fn add_folder<W: Write>(tar: &mut tar::Builder<W>, dir: &Path, name: &str, depth: u32) -> Res<u32> {
    tar.append_dir(name, dir)?;
    let mut n = 0;
    for e in std::fs::read_dir(dir)? {
        let p = e?.path();
        let meta = p.symlink_metadata()?;
        let Some(base) = p.file_name().and_then(|b| b.to_str()) else { continue };
        let inside = format!("{name}/{base}");
        if meta.is_dir() && depth < 32 {
            n += add_folder(tar, &p, &inside, depth + 1)?;
        } else if meta.is_file() && !is_part_file(&p) {
            tar.append_path_with_name(&p, inside)?;
            n += 1;
        }
    }
    Ok(n)
}

pub fn restore(dir: &Path, args: &[String]) -> Res<()> {
    let from = args.first().ok_or("usage: kodiakd restore FILE.tar.gz")?;
    // Unpack beside the data folder first, so that a damaged backup
    // changes nothing.
    let base = dir.file_name().and_then(|n| n.to_str()).ok_or("the data folder needs a name")?;
    let fresh = dir.with_file_name(format!("{base}.restoring"));
    if fresh.exists() {
        return Err(format!("{} is in the way (left by a restore that did not finish?); move it away first", fresh.display()).into());
    }
    if let Ok(cfg) = std::fs::read_to_string(dir.join("config.toml")).map_err(|_| ()).and_then(|t| toml::from_str::<Config>(&t).map_err(|_| ())) {
        if std::net::TcpListener::bind((cfg.bind.as_str(), cfg.port)).is_err() {
            return Err("the server seems to be running; stop it first".into());
        }
    }
    std::fs::create_dir_all(&fresh)?;
    let result = unpack(from, &fresh);
    let n = match result {
        Ok(n) if fresh.join("config.toml").is_file() => n,
        other => {
            let _ = std::fs::remove_dir_all(&fresh); // only what was just unpacked
            return Err(match other {
                Err(e) => format!("{from}: {e}; nothing was changed").into(),
                Ok(_) => format!("{from} is not a Kodiak backup; nothing was changed").into(),
            });
        }
    };
    let mut kept = None;
    if dir.exists() {
        let old = dir.with_file_name(format!("{base}.before-restore-{}", now()));
        std::fs::rename(dir, &old)?;
        // A backup without the shared files leaves the ones that are here in use.
        if !fresh.join("files").exists() && old.join("files").exists() {
            std::fs::rename(old.join("files"), fresh.join("files"))?;
        }
        kept = Some(old);
    }
    std::fs::rename(&fresh, dir)?;
    println!("kodiakd: put back {n} files into {}", dir.display());
    if let Some(old) = kept {
        println!("kodiakd: what was there before is in {}", old.display());
    }
    Ok(())
}

/// Only plain files and folders, only under the names a backup has.
fn unpack(from: &str, to: &Path) -> Res<u32> {
    let mut tar = tar::Archive::new(GzDecoder::new(std::fs::File::open(from)?));
    let mut n = 0;
    for e in tar.entries()? {
        let mut e = e?;
        let path = e.path()?.into_owned();
        let parts: Vec<String> = path.components().map(|c| c.as_os_str().to_string_lossy().into_owned()).collect();
        let known = parts.len() >= 2 && parts[0] == "kodiak" && !parts.iter().any(|p| p == "..")
            && (parts.len() == 2 && FILES.contains(&parts[1].as_str()) || FOLDERS.contains(&parts[1].as_str()) || parts[1] == "files");
        let kind = e.header().entry_type();
        if !known || !(kind.is_file() || kind.is_dir()) {
            return Err(format!("unexpected entry {}", path.display()).into());
        }
        let dest = parts[1..].iter().fold(to.to_path_buf(), |p, c| p.join(c));
        if kind.is_dir() {
            std::fs::create_dir_all(&dest)?;
            continue;
        }
        if let Some(p) = dest.parent() {
            std::fs::create_dir_all(p)?;
        }
        let shared = parts[1] == "files";
        let mtime = e.header().mtime().unwrap_or(0);
        let mut f = std::fs::OpenOptions::new().write(true).create_new(true).mode(if shared { 0o644 } else { 0o600 }).open(&dest)?;
        std::io::copy(&mut e, &mut f)?;
        // dates matter to folders whose files expire
        let _ = f.set_modified(UNIX_EPOCH + Duration::from_secs(mtime));
        n += 1;
    }
    Ok(n)
}
