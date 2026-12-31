import com.luka.carplay.connectivity.UsbUpmixLevel;

import java.io.File;

public final class UsbUpmixLevelTest {
    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }

    public static void main(String[] args) throws Exception {
        File dir = File.createTempFile("usbupmix", "");
        check(dir.delete() && dir.mkdir(), "temp dir");
        String path = new File(dir, "level").getPath();
        check(UsbUpmixLevel.load(path) == -1, "missing file");
        for (int level = 2; level >= 0; level--)
            check(UsbUpmixLevel.store(path, level) && UsbUpmixLevel.load(path) == level, "level " + level);
        long stamp = 1000000000000L;
        check(new File(path).setLastModified(stamp), "stamp");
        check(UsbUpmixLevel.store(path, 0) && new File(path).lastModified() == stamp, "unchanged level is not rewritten");
        check(!UsbUpmixLevel.store(path, 3) && UsbUpmixLevel.load(path) == 0, "bad level refused");
        check(!UsbUpmixLevel.store(new File(dir, "none/level").getPath(), 1), "no directory, no file");
        check(!new File(path + ".new").exists(), "no leftover");
        check(new File(path).delete() && dir.delete(), "clean up");
        System.out.println("UsbUpmixLevelTest: OK");
    }
}
