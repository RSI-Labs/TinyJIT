import java.nio.file.Files;
import java.nio.file.Paths;

public class startup {
  public static void main(String[] args) throws Exception {
    String raw = System.getProperty("os.name").toLowerCase();
    String os = raw.contains("mac") ? "macos" : raw.contains("linux") ? "linux" : raw;
    String cwd = System.getProperty("user.dir");
    long pid = ProcessHandle.current().pid();
    if (pid <= 0) throw new RuntimeException("bad pid");
    byte[] data = Files.readAllBytes(Paths.get("/etc/hosts"));
    int n = data.length;
    System.out.println(os);
    System.out.println(cwd);
    System.out.println(n + " " + (data[0] & 255) + " " + (data[n / 2] & 255) +
                       " " + (data[n - 1] & 255));
  }
}
