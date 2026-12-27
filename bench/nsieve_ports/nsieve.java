public class nsieve {
    static void run(int m) {
        boolean[] flags = new boolean[m];
        int count = 0;
        for (int i = 2; i < m; i++) {
            if (!flags[i]) {
                count++;
                for (int j = i + i; j < m; j += i) {
                    flags[j] = true;
                }
            }
        }
        System.out.printf("Primes up to %8d %8d%n", m, count);
    }

    public static void main(String[] args) {
        int n = args.length > 0 ? Integer.parseInt(args[0]) : 4;
        for (int i = 0; i < 3; i++) {
            run(10000 << (n - i));
        }
    }
}
