import java.nio.file.*;
import java.util.jar.JarFile;
import org.objectweb.asm.*;
import org.objectweb.asm.tree.*;

/** Calls CarPlayStartupOrder at the end of StartupManager.initQueuesForLastmode. The stock queues
 *  are built first and stay as they are. */
public final class StartupOrderPatch {
    private static final String MANAGER = "de/audi/atip/startup/StartupManager";
    private static final String HOOKS = "de/audi/atip/startup/CarPlayStartupOrder";

    public static void main(String[] args) throws Exception {
        byte[] input;
        try (JarFile jar = new JarFile(args[0])) { input = TransportDevicePatch.read(jar, MANAGER); }
        String hash = TransportDevicePatch.sha(input);
        TransportDevicePatch.require(
            /* US MU1316 / EU MU1329 / CN MU1003 */
            hash.equals("0ff74ae604e41e679b34b3d79d63417e3ae644468ef9f978f8e332e9ab40afa2")
            /* CN MU1301 / MU1404 */
            || hash.equals("ba539292e39b81e94d9979987fb455c1483d4d5a06564ea6774a6b52b37df406"),
            "Unrecognized StartupManager sha256=" + hash);

        ClassNode c = new ClassNode();
        new ClassReader(input).accept(c, 0);
        c.version = Opcodes.V1_4;
        int edits = 0;
        for (MethodNode m : c.methods) {
            if (!m.name.equals("initQueuesForLastmode") || !m.desc.equals("()V")) continue;
            for (AbstractInsnNode n : m.instructions.toArray()) {
                if (n.getOpcode() != Opcodes.RETURN) continue;
                InsnList hook = new InsnList();
                hook.add(new VarInsnNode(Opcodes.ALOAD, 0));
                hook.add(new VarInsnNode(Opcodes.ALOAD, 0));
                hook.add(new FieldInsnNode(Opcodes.GETFIELD, MANAGER, "delayedQueue", "Ljava/util/List;"));
                hook.add(new MethodInsnNode(Opcodes.INVOKESTATIC, HOOKS, "onQueuesReady",
                    "(L" + MANAGER + ";Ljava/util/List;)V", false));
                m.instructions.insertBefore(n, hook);
                edits++;
            }
        }
        TransportDevicePatch.require(edits == 1, "Expected 1 StartupManager edit, got " + edits);

        ClassWriter out = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        c.accept(out);
        Path path = Paths.get(args[1], MANAGER + ".class");
        Files.createDirectories(path.getParent());
        Files.write(path, out.toByteArray());
    }
}
