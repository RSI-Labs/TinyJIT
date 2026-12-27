use std::env;

fn main() {
    let n: usize = env::args()
        .nth(1)
        .and_then(|s| s.parse().ok())
        .unwrap_or(512);
    let size = n * n;
    let mut a = vec![0i32; size];
    let mut b = vec![0i32; size];
    let mut d = vec![0i32; size];
    let mut c = vec![0i32; size];
    for i in 0..size {
        a[i] = ((i * 7 + 3) % 10) as i32;
        b[i] = ((i * 3 + 1) % 10) as i32;
    }
    let mut sum_add: i64 = 0;
    for i in 0..size {
        let v = a[i] + b[i];
        d[i] = v;
        sum_add = (sum_add + v as i64) % 1000003;
    }
    let mut sum_mul: i64 = 0;
    for r in 0..n {
        for col in 0..n {
            let mut s: i32 = 0;
            for k in 0..n {
                s += a[r * n + k] * b[k * n + col];
            }
            c[r * n + col] = s;
            sum_mul = (sum_mul + s as i64) % 1000003;
        }
    }
    println!("{} {}", sum_add, sum_mul);
}
