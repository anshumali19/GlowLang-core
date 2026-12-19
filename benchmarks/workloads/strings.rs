fn main() {
    let mut parts: Vec<String> = Vec::new();
    let mut i = 0;
    while i < 200_000 {
        parts.push(format!("item{}", i));
        i += 1;
    }
    let mut total = 0;
    for p in &parts {
        total += p.len();
    }
    let csv = "a,b,c,d,e,f,g,h";
    let mut n = 0;
    i = 0;
    while i < 50_000 {
        let fields: Vec<&str> = csv.split(',').collect();
        n += fields.len();
        i += 1;
    }
    println!("{}", total);
    println!("{}", n);
}
