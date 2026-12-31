import java.nio.file.*;
import java.util.jar.JarFile;
import org.objectweb.asm.*;
import org.objectweb.asm.tree.*;

/** Tells StartupDomainRetry about every blocking DSIStartup.startDomain request. The stock request
 *  and the stock wait stay as they are; the hook only runs between them. */
public final class DomainStartPatch {
    private static final String HANDLER = "de/audi/atip/startup/DomainHandler";
    private static final String HOOKS = "com/luka/carplay/core/StartupDomainRetry";

    public static void main(String[] args) throws Exception {
        byte[] input;
        try (JarFile jar = new JarFile(args[0])) { input = TransportDevicePatch.read(jar, HANDLER); }
        String hash = TransportDevicePatch.sha(input);
        TransportDevicePatch.require(
            /* US MU1316 / EU MU1329 / CN MU1003 */
            hash.equals("90b6dd1992bf79b1ee011eb43476696c8b7308fdeaeaa03071550409ff261354")
            /* CN MU1301 / MU1404 */
            || hash.equals("9ee7bf34dad4215ba9a47afdfe153c6b36a4777d9a787d777c4ec7163deef3de"),
            "Unrecognized DomainHandler sha256=" + hash);

        ClassNode c = new ClassNode();
        new ClassReader(input).accept(c, 0);
        c.version = Opcodes.V1_4;
        int edits = 0;
        for (MethodNode m : c.methods) {
            if (!m.name.equals("doStartDomain") || !m.desc.equals("(II)I")) continue;
            for (AbstractInsnNode n : m.instructions.toArray()) {
                if (n.getOpcode() != Opcodes.INVOKEINTERFACE
                        || !((MethodInsnNode) n).name.equals("startDomain")) continue;
                InsnList hook = new InsnList();
                hook.add(new VarInsnNode(Opcodes.ALOAD, 0));
                hook.add(new VarInsnNode(Opcodes.ILOAD, 1));
                hook.add(new VarInsnNode(Opcodes.ILOAD, 2));
                hook.add(new MethodInsnNode(Opcodes.INVOKESTATIC, HOOKS, "onRequested",
                    "(L" + HANDLER + ";II)V", false));
                m.instructions.insert(n, hook);
                edits++;
            }
        }
        TransportDevicePatch.require(edits == 1, "Expected 1 DomainHandler edit, got " + edits);

        ClassWriter out = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        c.accept(out);
        Path path = Paths.get(args[1], HANDLER + ".class");
        Files.createDirectories(path.getParent());
        Files.write(path, out.toByteArray());
    }
}
