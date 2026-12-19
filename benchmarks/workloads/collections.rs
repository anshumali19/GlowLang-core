use std::collections::HashMap;

fn main() {
    let mut l: Vec<i64> = Vec::new();
    let mut i: i64 = 0;
    while i < 1_000_000 {
        l.push(i * 2);
        i += 1;
    }
    let mut s: i64 = 0;
    for x in &l {
        s += x;
    }
    let mut d: HashMap<String, i64> = HashMap::new();
    i = 0;
    while i < 200_000 {
        d.insert(format!("k{}", i), i);
        i += 1;
    }
    let mut hits = 0;
    i = 0;
    while i < 200_000 {
        if d[&format!("k{}", i)] == i {
            hits += 1;
        }
        i += 1;
    }
    println!("{}", s);
    println!("{}", hits);
}
