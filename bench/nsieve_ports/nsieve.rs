use std::env;

fn nsieve(m: usize) {
    let mut flags = vec![false; m];
    let mut count = 0usize;
    for i in 2..m {
        if !flags[i] {
            count += 1;
            let mut j = i + i;
            while j < m {
                flags[j] = true;
                j += i;
            }
        }
    }
    println!("Primes up to {:8} {:8}", m, count);
}

fn main() {
    let n: i32 = env::args()
        .nth(1)
        .and_then(|s| s.parse().ok())
        .unwrap_or(4);
    for i in 0..3 {
        nsieve((10000usize) << (n - i));
    }
}
