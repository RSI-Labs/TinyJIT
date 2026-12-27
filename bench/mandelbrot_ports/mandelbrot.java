import java.security.MessageDigest;

public class mandelbrot {
    static int mandel(double cr, double ci) {
        double zr = 0.0, zi = 0.0, tr = 0.0, ti = 0.0;
        for (int iter = 0; iter < 50; iter++) {
            zi = (zr + zr) * zi + ci;
            zr = tr - ti + cr;
            tr = zr * zr;
            ti = zi * zi;
            if (tr + ti > 4.0) return 0;
        }
        return 1;
    }

    public static void main(String[] args) throws Exception {
        int n = args.length > 0 ? Integer.parseInt(args[0]) : 200;
        int size = (n + 7) / 8 * 8;
        int chunk = size / 8;
        double inv = 2.0 / (double)size;
        double[] xloc = new double[size];
        for (int i = 0; i < size; i++) xloc[i] = (double)i * inv - 1.5;
        byte[] pixels = new byte[size * chunk];
        for (int y = 0; y < size; y++) {
            double ci = (double)y * inv - 1.0;
            int offset = y * chunk;
            for (int x = 0; x < chunk; x++) {
                int b = 0;
                int base = x * 8;
                for (int k = 0; k < 8; k++) {
                    b = b * 2 + mandel(xloc[base + k], ci);
                }
                pixels[offset + x] = (byte)b;
            }
        }
        System.out.println("P4");
        System.out.println(size + " " + size);
        byte[] digest = MessageDigest.getInstance("MD5").digest(pixels);
        StringBuilder sb = new StringBuilder(32);
        for (byte v : digest) sb.append(String.format("%02x", v));
        System.out.println(sb.toString());
    }
}
