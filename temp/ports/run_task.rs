use std::fs;

fn main() {
    let path = "temp/state.txt";
    let mut seed = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap()
        .as_nanos() as u64
        ^ (std::process::id() as u64);
    for _ in 0..100 {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        let r = (seed as u32) % 1_000_000;
        let s = format!("{}\n", r);
        fs::write(path, &s).unwrap();
        let back = fs::read_to_string(path).unwrap();
        if back != s {
            std::process::exit(2);
        }
    }
    println!("ok 100");
}
