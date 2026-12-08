use crate::config::paths;
use std::fs;
use std::path::Path;
use std::time::{Duration, SystemTime};

#[derive(Default, Debug, Clone)]
pub struct KvSweepStats {
    pub removed_files: usize,
    pub freed_bytes: u64,
}

fn sweep_dir(dir: &Path, cutoff: SystemTime, stats: &mut KvSweepStats) {
    let Ok(rd) = fs::read_dir(dir) else {
        return;
    };
    for ent in rd.flatten() {
        let p = ent.path();
        let Ok(meta) = fs::symlink_metadata(&p) else {
            continue;
        };
        if meta.is_dir() {
            sweep_dir(&p, cutoff, stats);
            let _ = fs::remove_dir(&p);
        } else if meta.is_file() {
            let mtime = meta.modified().unwrap_or(SystemTime::UNIX_EPOCH);
            if mtime < cutoff {
                let sz = meta.len();
                if fs::remove_file(&p).is_ok() {
                    stats.removed_files += 1;
                    stats.freed_bytes += sz;
                }
            }
        }
    }
}

pub fn sweep_kv_cache(ttl_hours: u64) -> KvSweepStats {
    let mut stats = KvSweepStats::default();
    if ttl_hours == 0 {
        return stats;
    }
    let Some(cutoff) = SystemTime::now().checked_sub(Duration::from_secs(ttl_hours * 3600)) else {
        return stats;
    };
    let p = paths();
    for dir in [&p.kv_cache, &p.splash_kv_cache] {
        if dir.exists() {
            sweep_dir(dir, cutoff, &mut stats);
        }
    }
    stats
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn zero_ttl_skips_sweep() {
        let r = sweep_kv_cache(0);
        assert_eq!(r.removed_files, 0);
    }
}
