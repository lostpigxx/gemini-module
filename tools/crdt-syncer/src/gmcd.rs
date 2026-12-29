//! GMCD v2 CONTEXT wire-format codec, causal inclusion, and intersection.
//!
//! Strictly matches `modules/gemini-crdt/src/crdt_codec.cc` (`EncodeContext` / `DecodeContext`).
//!
//! Wire format:
//! - Header: `"GMCD"` (4 bytes) + version `2` (u8) + kind `2` (`kContext`, u8) + type `0` (u8) + flags `0` (u8)
//! - Site table: `varint(ns)`, followed by `ns` length-prefixed byte strings
//! - Writer table: `varint(nw)`, followed by `nw` entries of `(varint(site_idx), varint(gen), le_u64(wid))`
//! - Generation watermarks: `varint(write_gen)`, `varint(folded_gen)`
//!   with invariant `folded_gen == 0 || write_gen >= folded_gen + 1`
//! - Context map: `varint(m)`, followed by `m` entries of `(varint(writer_idx), varint(k), k * (varint(lo), varint(hi)))`
//!   where each interval `(lo, hi)` represents `(lo, hi]` with `lo < hi`.

use std::collections::{BTreeMap, BTreeSet};
use thiserror::Error;

pub const GMCD_CONTEXT_HEADER: [u8; 8] = [b'G', b'M', b'C', b'D', 2, 2, 0, 0];

#[derive(Debug, Error, PartialEq, Eq)]
pub enum GmcdError {
    #[error("not a GMCD v2 CONTEXT encoding")]
    InvalidHeader,
    #[error("truncated varint")]
    TruncatedVarint,
    #[error("varint overflow")]
    VarintOverflow,
    #[error("non-minimal varint")]
    NonMinimalVarint,
    #[error("varint too long")]
    VarintTooLong,
    #[error("truncated site name")]
    TruncatedSiteName,
    #[error("site index out of range")]
    SiteIndexOutOfRange,
    #[error("truncated writer id")]
    TruncatedWriterId,
    #[error("invalid generation pair (write_gen={write_gen}, folded_gen={folded_gen})")]
    InvalidGenerationPair { write_gen: u64, folded_gen: u64 },
    #[error("writer index out of range")]
    WriterIndexOutOfRange,
    #[error("invalid interval ({lo}, {hi})")]
    InvalidInterval { lo: u64, hi: u64 },
    #[error("trailing bytes in CONTEXT")]
    TrailingBytes,
}

/// Canonical writer identity in GMCD v2: `(site, gen, wid)`.
#[derive(Debug, Clone, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct WriterKey {
    pub site: Vec<u8>,
    pub gen: u64,
    pub wid: u64,
}

/// Decoded GMCD v2 `CONTEXT` payload.
#[derive(Debug, Clone, PartialEq, Eq, Default)]
pub struct DecodedContext {
    pub write_gen: u64,
    pub folded_gen: u64,
    pub entries: BTreeMap<WriterKey, Vec<(u64, u64)>>,
}

fn read_varint(data: &[u8], pos: &mut usize) -> Result<u64, GmcdError> {
    let mut shift: u32 = 0;
    let mut value: u64 = 0;
    let n = data.len();
    for i in 0..10 {
        if *pos >= n {
            return Err(GmcdError::TruncatedVarint);
        }
        let b = data[*pos];
        *pos += 1;
        if i == 9 && b > 1 {
            return Err(GmcdError::VarintOverflow);
        }
        value |= ((b & 0x7F) as u64) << shift;
        if (b & 0x80) == 0 {
            if i > 0 && b == 0 {
                return Err(GmcdError::NonMinimalVarint);
            }
            return Ok(value);
        }
        shift += 7;
    }
    Err(GmcdError::VarintTooLong)
}

fn put_varint(out: &mut Vec<u8>, mut v: u64) {
    loop {
        let b = (v & 0x7F) as u8;
        v >>= 7;
        if v != 0 {
            out.push(b | 0x80);
        } else {
            out.push(b);
            return;
        }
    }
}

fn decode_sites(data: &[u8], pos: &mut usize) -> Result<Vec<Vec<u8>>, GmcdError> {
    let nbytes = data.len();
    let ns = read_varint(data, pos)? as usize;
    let mut sites = Vec::with_capacity(ns.min(1024));
    for _ in 0..ns {
        let len = read_varint(data, pos)? as usize;
        if len > nbytes.saturating_sub(*pos) {
            return Err(GmcdError::TruncatedSiteName);
        }
        sites.push(data[*pos..*pos + len].to_vec());
        *pos += len;
    }
    Ok(sites)
}

fn decode_writers(
    data: &[u8],
    pos: &mut usize,
    sites: &[Vec<u8>],
) -> Result<Vec<WriterKey>, GmcdError> {
    let nbytes = data.len();
    let nw = read_varint(data, pos)? as usize;
    let mut writers = Vec::with_capacity(nw.min(4096));
    for _ in 0..nw {
        let s = read_varint(data, pos)? as usize;
        if s >= sites.len() {
            return Err(GmcdError::SiteIndexOutOfRange);
        }
        let gen = read_varint(data, pos)?;
        if 8 > nbytes.saturating_sub(*pos) {
            return Err(GmcdError::TruncatedWriterId);
        }
        let wid = u64::from_le_bytes(data[*pos..*pos + 8].try_into().unwrap());
        *pos += 8;
        writers.push(WriterKey {
            site: sites[s].clone(),
            gen,
            wid,
        });
    }
    Ok(writers)
}

fn decode_context_entries(
    data: &[u8],
    pos: &mut usize,
    writers: &[WriterKey],
) -> Result<BTreeMap<WriterKey, Vec<(u64, u64)>>, GmcdError> {
    let m = read_varint(data, pos)? as usize;
    let mut entries = BTreeMap::new();
    for _ in 0..m {
        let w = read_varint(data, pos)? as usize;
        if w >= writers.len() {
            return Err(GmcdError::WriterIndexOutOfRange);
        }
        let k = read_varint(data, pos)? as usize;
        let mut ivs = Vec::with_capacity(k.min(256));
        for _ in 0..k {
            let lo = read_varint(data, pos)?;
            let hi = read_varint(data, pos)?;
            if lo >= hi {
                return Err(GmcdError::InvalidInterval { lo, hi });
            }
            ivs.push((lo, hi));
        }
        entries.insert(writers[w].clone(), ivs);
    }
    Ok(entries)
}

/// Decode a GMCD v2 CONTEXT byte slice.
pub fn decode_context(data: &[u8]) -> Result<DecodedContext, GmcdError> {
    if data.len() < 8 || data[..8] != GMCD_CONTEXT_HEADER {
        return Err(GmcdError::InvalidHeader);
    }
    let mut pos = 8;

    let sites = decode_sites(data, &mut pos)?;
    let writers = decode_writers(data, &mut pos, &sites)?;

    let write_gen = read_varint(data, &mut pos)?;
    let folded_gen = read_varint(data, &mut pos)?;
    if folded_gen > 0 && write_gen < folded_gen.saturating_add(1) {
        return Err(GmcdError::InvalidGenerationPair {
            write_gen,
            folded_gen,
        });
    }

    let entries = decode_context_entries(data, &mut pos, &writers)?;

    if pos != data.len() {
        return Err(GmcdError::TrailingBytes);
    }

    Ok(DecodedContext {
        write_gen,
        folded_gen,
        entries,
    })
}

/// Encode a canonical GMCD v2 CONTEXT payload.
pub fn encode_context(ctx: &DecodedContext) -> Vec<u8> {
    let non_empty: Vec<(&WriterKey, &Vec<(u64, u64)>)> = ctx
        .entries
        .iter()
        .filter(|(_, ivs)| !ivs.is_empty())
        .collect();

    let mut sites: Vec<&[u8]> = non_empty
        .iter()
        .map(|(w, _)| w.site.as_slice())
        .collect::<BTreeSet<_>>()
        .into_iter()
        .collect();
    sites.sort_unstable();

    let site_index: BTreeMap<&[u8], usize> = sites
        .iter()
        .enumerate()
        .map(|(i, s)| (*s, i))
        .collect();

    // BTreeMap keys are already sorted by (site, gen, wid), which matches (site_index[site], gen, wid).
    let mut out = Vec::with_capacity(64 + non_empty.len() * 24);
    out.extend_from_slice(&GMCD_CONTEXT_HEADER);

    put_varint(&mut out, sites.len() as u64);
    for s in &sites {
        put_varint(&mut out, s.len() as u64);
        out.extend_from_slice(s);
    }

    put_varint(&mut out, non_empty.len() as u64);
    for (w, _) in &non_empty {
        put_varint(&mut out, site_index[w.site.as_slice()] as u64);
        put_varint(&mut out, w.gen);
        out.extend_from_slice(&w.wid.to_le_bytes());
    }

    put_varint(&mut out, ctx.write_gen);
    put_varint(&mut out, ctx.folded_gen);

    put_varint(&mut out, non_empty.len() as u64);
    for (i, (_, ivs)) in non_empty.iter().enumerate() {
        put_varint(&mut out, i as u64);
        put_varint(&mut out, ivs.len() as u64);
        for &(lo, hi) in *ivs {
            put_varint(&mut out, lo);
            put_varint(&mut out, hi);
        }
    }

    out
}

/// Returns `true` when normalized interval list `a` covers every point in `b`.
pub fn intervals_include(a: &[(u64, u64)], b: &[(u64, u64)]) -> bool {
    let mut i = 0;
    for &(lo, hi) in b {
        while i < a.len() && a[i].1 < hi {
            i += 1;
        }
        if i >= a.len() || a[i].0 > lo {
            return false;
        }
    }
    true
}

/// Returns `true` when decoded CONTEXT `remote` covers every dot and generation watermark in `local`.
///
/// Honors the GMCD v2 implicit infinite context theorem:
/// any writer with `w.gen < folded_gen` and `w ∉ entries` semantically covers `(0, ∞]`.
pub fn context_includes(remote: &DecodedContext, local: &DecodedContext) -> bool {
    if remote.write_gen < local.write_gen || remote.folded_gen < local.folded_gen {
        return false;
    }
    for (w, ivs) in &local.entries {
        if ivs.is_empty() {
            continue;
        }
        if w.gen < remote.folded_gen && !remote.entries.contains_key(w) {
            continue;
        }
        match remote.entries.get(w) {
            Some(a_ivs) if intervals_include(a_ivs, ivs) => {}
            _ => return false,
        }
    }
    if local.folded_gen > 0 {
        for w in remote.entries.keys() {
            if w.gen < local.folded_gen && !local.entries.contains_key(w) {
                return false;
            }
        }
    }
    true
}

/// Intersect a list of decoded CONTEXTs for `CRDT.GC key FLOOR`.
///
/// Under GMCD v2, if a site has `w.gen < folded_gen` and `w ∉ entries`, `w` was reclaimed on that
/// site and semantically covers `(0, ∞]` (identity element for intersection on `w`).
pub fn intersect_contexts(contexts: &[DecodedContext]) -> BTreeMap<WriterKey, Vec<(u64, u64)>> {
    if contexts.is_empty() {
        return BTreeMap::new();
    }
    let mut all_writers = BTreeSet::new();
    for c in contexts {
        for w in c.entries.keys() {
            all_writers.insert(w.clone());
        }
    }

    let mut result = BTreeMap::new();
    for w in all_writers {
        let mut cur: Option<Vec<(u64, u64)>> = None;
        for c in contexts {
            match c.entries.get(&w) {
                None => {
                    if w.gen < c.folded_gen {
                        // Reclaimed on this site -> implicit (0, inf].
                        continue;
                    }
                    cur = Some(Vec::new());
                    break;
                }
                Some(b) => match cur {
                    None => {
                        cur = Some(b.clone());
                    }
                    Some(prev) => {
                        let mut out = Vec::new();
                        let (mut i, mut j) = (0, 0);
                        while i < prev.len() && j < b.len() {
                            let lo = prev[i].0.max(b[j].0);
                            let hi = prev[i].1.min(b[j].1);
                            if lo < hi {
                                out.push((lo, hi));
                            }
                            if prev[i].1 < b[j].1 {
                                i += 1;
                            } else {
                                j += 1;
                            }
                        }
                        if out.is_empty() {
                            cur = Some(out);
                            break;
                        }
                        cur = Some(out);
                    }
                },
            }
        }
        if let Some(ivs) = cur {
            if !ivs.is_empty() {
                result.insert(w, ivs);
            }
        }
    }
    result
}

#[cfg(test)]
mod tests {
    use super::*;
    use proptest::prelude::*;

    fn mk_writer(site: &str, gen: u64, wid: u64) -> WriterKey {
        WriterKey {
            site: site.as_bytes().to_vec(),
            gen,
            wid,
        }
    }

    #[test]
    fn roundtrip_empty_context() {
        let ctx = DecodedContext::default();
        let bytes = encode_context(&ctx);
        assert_eq!(&bytes[..8], &GMCD_CONTEXT_HEADER);
        let decoded = decode_context(&bytes).unwrap();
        assert_eq!(decoded, ctx);
    }

    #[test]
    fn roundtrip_multi_site_with_generations() {
        let mut entries = BTreeMap::new();
        entries.insert(mk_writer("dc1", 2, 0x1122334455667788), vec![(0, 10), (15, 25)]);
        entries.insert(mk_writer("dc2", 1, 42), vec![(0, 100)]);
        let ctx = DecodedContext {
            write_gen: 3,
            folded_gen: 2,
            entries,
        };
        let bytes = encode_context(&ctx);
        let decoded = decode_context(&bytes).unwrap();
        assert_eq!(decoded, ctx);
    }

    #[test]
    fn rejects_invalid_header_and_gen_pair() {
        assert_eq!(decode_context(b"GMCD\x01\x02\x00\x00"), Err(GmcdError::InvalidHeader));

        // Manually construct write_gen=1, folded_gen=1 (violates write_gen >= folded_gen + 1)
        let mut bad = GMCD_CONTEXT_HEADER.to_vec();
        bad.extend_from_slice(&[0, 0, 1, 1, 0]);
        assert!(matches!(
            decode_context(&bad),
            Err(GmcdError::InvalidGenerationPair {
                write_gen: 1,
                folded_gen: 1
            })
        ));
    }

    #[test]
    fn rejects_non_minimal_varint() {
        let mut bad = GMCD_CONTEXT_HEADER.to_vec();
        // ns = 0 encoded non-minimally as 0x80 0x00
        bad.extend_from_slice(&[0x80, 0x00, 0, 0, 0, 0]);
        assert_eq!(decode_context(&bad), Err(GmcdError::NonMinimalVarint));
    }

    #[test]
    fn decode_context_rejects_malformed_sections() {
        assert_eq!(decode_context(b"short"), Err(GmcdError::InvalidHeader));

        // Truncated site name (ns=1, len=5, only 2 bytes present).
        let mut trunc_site = GMCD_CONTEXT_HEADER.to_vec();
        trunc_site.extend_from_slice(&[1, 5, b'a', b'b']);
        assert_eq!(decode_context(&trunc_site), Err(GmcdError::TruncatedSiteName));

        // Site index out of range (ns=1 "a", nw=1, site_idx=1).
        let mut bad_site = GMCD_CONTEXT_HEADER.to_vec();
        bad_site.extend_from_slice(&[1, 1, b'a', 1, 1]);
        assert_eq!(decode_context(&bad_site), Err(GmcdError::SiteIndexOutOfRange));

        // Truncated 8-byte writer id (ns=1 "a", nw=1, site=0, gen=0, only 4 bytes).
        let mut trunc_wid = GMCD_CONTEXT_HEADER.to_vec();
        trunc_wid.extend_from_slice(&[1, 1, b'a', 1, 0, 0, 1, 2, 3, 4]);
        assert_eq!(decode_context(&trunc_wid), Err(GmcdError::TruncatedWriterId));

        // Invalid generation pair: folded_gen=2 with write_gen=2 (< folded_gen + 1).
        let mut bad_gen = GMCD_CONTEXT_HEADER.to_vec();
        bad_gen.extend_from_slice(&[0, 0, 2, 2, 0]);
        assert_eq!(
            decode_context(&bad_gen),
            Err(GmcdError::InvalidGenerationPair {
                write_gen: 2,
                folded_gen: 2,
            })
        );

        // Writer index out of range (ns=0, nw=0, wg=0, fg=0, m=1, w=0).
        let mut bad_writer = GMCD_CONTEXT_HEADER.to_vec();
        bad_writer.extend_from_slice(&[0, 0, 0, 0, 1, 0]);
        assert_eq!(
            decode_context(&bad_writer),
            Err(GmcdError::WriterIndexOutOfRange)
        );

        // Invalid interval lo >= hi (ns=1 "a", nw=1, site=0, gen=0, wid=1, wg=0, fg=0, m=1, w=0, k=1, lo=5, hi=5).
        let mut bad_iv = GMCD_CONTEXT_HEADER.to_vec();
        bad_iv.extend_from_slice(&[1, 1, b'a', 1, 0, 0]);
        bad_iv.extend_from_slice(&1u64.to_le_bytes());
        bad_iv.extend_from_slice(&[0, 0, 1, 0, 1, 5, 5]);
        assert_eq!(
            decode_context(&bad_iv),
            Err(GmcdError::InvalidInterval { lo: 5, hi: 5 })
        );

        // Trailing bytes after valid empty context.
        let mut trailing = GMCD_CONTEXT_HEADER.to_vec();
        trailing.extend_from_slice(&[0, 0, 0, 0, 0, 0xFF]);
        assert_eq!(decode_context(&trailing), Err(GmcdError::TrailingBytes));
    }

    #[test]
    fn implicit_infinite_context_on_reclaimed_writers() {
        let w_old = mk_writer("dc1", 0, 1);
        let w_new = mk_writer("dc1", 2, 2);

        let mut local_entries = BTreeMap::new();
        local_entries.insert(w_old.clone(), vec![(0, 50)]);
        local_entries.insert(w_new.clone(), vec![(0, 10)]);
        let local = DecodedContext {
            write_gen: 2,
            folded_gen: 0,
            entries: local_entries,
        };

        // Remote has folded_gen = 1 and dropped w_old (gen 0 < 1).
        let mut remote_entries = BTreeMap::new();
        remote_entries.insert(w_new.clone(), vec![(0, 20)]);
        let remote = DecodedContext {
            write_gen: 2,
            folded_gen: 1,
            entries: remote_entries,
        };

        assert!(context_includes(&remote, &local));
        assert!(!context_includes(&local, &remote));

        // Intersection treats reclaimed w_old on remote as (0, inf], keeping local's (0, 50].
        let inter = intersect_contexts(&[local, remote]);
        assert_eq!(inter.get(&w_old), Some(&vec![(0, 50)]));
        assert_eq!(inter.get(&w_new), Some(&vec![(0, 10)]));
    }

    #[test]
    fn intersect_disjoint_and_overlapping() {
        let w = mk_writer("dc1", 0, 7);
        let mut c1 = DecodedContext::default();
        c1.entries.insert(w.clone(), vec![(0, 10), (20, 40)]);
        let mut c2 = DecodedContext::default();
        c2.entries.insert(w.clone(), vec![(5, 25), (35, 50)]);

        let inter = intersect_contexts(&[c1, c2]);
        assert_eq!(inter.get(&w), Some(&vec![(5, 10), (20, 25), (35, 40)]));
    }

    fn arb_intervals() -> impl Strategy<Value = Vec<(u64, u64)>> {
        prop::collection::vec((1u64..20, 1u64..20), 0..5).prop_map(|gaps_and_lens| {
            let mut cur = 0u64;
            let mut out = Vec::new();
            for (gap, len) in gaps_and_lens {
                cur = cur.saturating_add(gap);
                let hi = cur.saturating_add(len);
                out.push((cur, hi));
                cur = hi;
            }
            out
        })
    }

    fn arb_context() -> impl Strategy<Value = DecodedContext> {
        let writer = (
            prop::sample::select(vec!["dc1", "dc2", "dc3"]),
            0u64..4,
            1u64..5,
        )
            .prop_map(|(s, g, w)| mk_writer(s, g, w));

        (
            0u64..3,
            0u64..3,
            prop::collection::btree_map(writer, arb_intervals(), 0..6),
        )
            .prop_map(|(fg, wg_extra, mut entries)| {
                entries.retain(|_, v| !v.is_empty());
                let write_gen = if fg == 0 {
                    wg_extra
                } else {
                    fg + 1 + wg_extra
                };
                DecodedContext {
                    write_gen,
                    folded_gen: fg,
                    entries,
                }
            })
    }

    proptest! {
        #[test]
        fn prop_encode_decode_roundtrip(ctx in arb_context()) {
            let enc = encode_context(&ctx);
            let dec = decode_context(&enc).unwrap();
            prop_assert_eq!(dec, ctx);
        }

        #[test]
        fn prop_context_includes_reflexive(ctx in arb_context()) {
            prop_assert!(context_includes(&ctx, &ctx));
        }

        #[test]
        fn prop_intersect_is_subset_of_each(a in arb_context(), b in arb_context()) {
            let inter = intersect_contexts(&[a.clone(), b.clone()]);
            let floor_ctx = DecodedContext {
                write_gen: 0,
                folded_gen: 0,
                entries: inter,
            };
            prop_assert!(context_includes(&a, &floor_ctx));
            prop_assert!(context_includes(&b, &floor_ctx));
        }
    }
}
