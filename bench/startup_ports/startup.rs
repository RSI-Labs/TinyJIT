use std::fs;

fn main() {
    let os = match std::env::consts::OS {
        "macos" => "macos",
        "linux" => "linux",
        other => other,
    };
    let cwd = std::env::current_dir().unwrap();
    let _pid = std::process::id();
    let data = fs::read("/etc/hosts").unwrap();
    let n = data.len();
    println!("{}", os);
    println!("{}", cwd.display());
    println!("{} {} {} {}", n, data[0], data[n / 2], data[n - 1]);
}
