public class Matrix {
  public static void main(String[] args) {
    int n = args.length > 0 ? Integer.parseInt(args[0]) : 512;
    int size = n * n;
    int[] a = new int[size];
    int[] b = new int[size];
    int[] d = new int[size];
    int[] c = new int[size];
    for (int i = 0; i < size; i++) {
      a[i] = (i * 7 + 3) % 10;
      b[i] = (i * 3 + 1) % 10;
    }
    long sumAdd = 0;
    for (int i = 0; i < size; i++) {
      int v = a[i] + b[i];
      d[i] = v;
      sumAdd = (sumAdd + v) % 1000003;
    }
    long sumMul = 0;
    for (int r = 0; r < n; r++) {
      for (int col = 0; col < n; col++) {
        int s = 0;
        for (int k = 0; k < n; k++) {
          s += a[r * n + k] * b[k * n + col];
        }
        c[r * n + col] = s;
        sumMul = (sumMul + s) % 1000003;
      }
    }
    System.out.println(sumAdd + " " + sumMul);
  }
}
