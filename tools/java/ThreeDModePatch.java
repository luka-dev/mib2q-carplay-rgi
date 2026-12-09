import java.nio.file.*;
import java.util.jar.JarFile;
import org.objectweb.asm.*;
import org.objectweb.asm.tree.*;

/** Keep the stock ThreeDMode class body; neutralize its slot-13 TM-connect reset
 *  when SoundControlUi has an active savedThreeDMode > 0. */
public final class ThreeDModePatch {
    private static final String THREE_D_MODE = "de/audi/tone/app/sound/ThreeDMode";

    public static void main(String[] args) throws Exception {
        byte[] input;
        try (JarFile jar = new JarFile(args[0])) {
            input = TransportDevicePatch.read(jar, THREE_D_MODE);
        }
        String hash = TransportDevicePatch.sha(input);
        TransportDevicePatch.require(
            hash.equals("f6e5d9d742a2696cb5da9f8cc07247d94aabe77907e1f90d62ac34526b950be7") // US MU1316 / EU MU1329 / CN MU1003
            || hash.equals("629dce1e37c7750ae0b1ac38500970c4fbf4a9e393b364b9b8c8ffa1710b4554"), // CN MU1404
            "Unrecognized ThreeDMode sha256=" + hash);
        ClassNode c = new ClassNode();
        new ClassReader(input).accept(c, 0);
        c.version = Opcodes.V1_4;
        int edits = 0;
        for (MethodNode method : c.methods) {
            if (!method.name.equals("updateConnectionStatus") || !method.desc.equals("(III)V")) continue;
            InsnList guard = new InsnList();
            LabelNode cont = new LabelNode();
            guard.add(new VarInsnNode(Opcodes.ILOAD, 1));
            guard.add(new MethodInsnNode(Opcodes.INVOKESTATIC,
                "com/luka/carplay/tone/SoundControlUi", "shouldSuppressThreeDResetOnConnect", "(I)Z", false));
            guard.add(new JumpInsnNode(Opcodes.IFEQ, cont));
            guard.add(new InsnNode(Opcodes.RETURN));
            guard.add(cont);
            method.instructions.insertBefore(method.instructions.getFirst(), guard);
            edits++;
        }
        TransportDevicePatch.require(edits == 1, "Expected updateConnectionStatus(III)V, got " + edits);
        ClassWriter out = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        c.accept(out);
        Path path = Paths.get(args[1], THREE_D_MODE + ".class");
        Files.createDirectories(path.getParent());
        Files.write(path, out.toByteArray());
    }
}
