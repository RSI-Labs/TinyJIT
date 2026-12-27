use std::env;

fn next_byte(state: &mut u64) -> u8 {
    *state = (*state * 37 + 17) % 1_000_003;
    (97 + (*state % 4)) as u8
}

fn build_prefix(pat: &[u8], pi: &mut [usize]) {
    let m = pat.len();
    let mut j = 0usize;
    for i in 1..m {
        let c = pat[i];
        while j > 0 && c != pat[j] {
            j = pi[j - 1];
        }
        if c == pat[j] {
            j += 1;
        }
        pi[i] = j;
    }
}

fn count_kmp(text: &[u8], pat: &[u8], pi: &[usize]) -> u64 {
    let n = text.len();
    let m = pat.len();
    if m == 0 || m > n {
        return 0;
    }
    let mut j = 0usize;
    let mut hits = 0u64;
    for &c in text {
        while j > 0 && c != pat[j] {
            j = pi[j - 1];
        }
        if c == pat[j] {
            j += 1;
        }
        if j == m {
            hits += 1;
            j = pi[j - 1];
        }
    }
    hits
}

fn search_kmp(text: &[u8], pat: &[u8], pi: &[usize]) -> i64 {
    let n = text.len();
    let m = pat.len();
    if m == 0 || m > n {
        return -1;
    }
    let mut j = 0usize;
    for (i, &c) in text.iter().enumerate() {
        while j > 0 && c != pat[j] {
            j = pi[j - 1];
        }
        if c == pat[j] {
            j += 1;
        }
        if j == m {
            return (i + 1 - m) as i64;
        }
    }
    -1
}

fn parse_arg(args: &[String], idx: usize, default: i64) -> i64 {
    args.get(idx)
        .and_then(|s| s.parse::<i64>().ok())
        .unwrap_or(default)
}

fn main() {
    let args: Vec<String> = env::args().skip(1).collect();
    let job = parse_arg(&args, 0, 0).max(0);
    let repeats = parse_arg(&args, 1, 8).max(0) as usize;
    let n = parse_arg(&args, 2, 262144).max(0) as usize;

    let m = 16usize + (job as usize % 33);
    let mut pat = vec![0u8; m];
    let mut pstate =
        1u64 + (((job as i128 * 104_729i128 + 12_345i128) % 1_000_002i128) as u64);
    for p in &mut pat {
        *p = next_byte(&mut pstate);
    }

    let mut text = vec![0u8; n];
    let mut state =
        1u64 + (((job as i128 * 7_919i128 + 777i128) % 1_000_002i128) as u64);
    let mut i = 0usize;
    while i < n {
        let mut f = 0;
        while f < 97 && i < n {
            text[i] = next_byte(&mut state);
            i += 1;
            f += 1;
        }
        let mut j = 0usize;
        while j < m && i < n {
            text[i] = pat[j];
            i += 1;
            j += 1;
        }
    }

    let mut pi = vec![0usize; m];
    build_prefix(&pat, &mut pi);
    let mut hits = 0u64;
    for _ in 0..repeats {
        hits += count_kmp(&text, &pat, &pi);
    }
    let first = search_kmp(&text, &pat, &pi);
    println!("{} {} {}", job, hits, first);
}
