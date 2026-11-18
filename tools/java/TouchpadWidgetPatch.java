import java.nio.file.*;
import java.util.jar.JarFile;
import org.objectweb.asm.*;
import org.objectweb.asm.tree.*;

/** Keep the firmware widget body. Pass its original TouchEvent to the three
 * TerminalMode model callbacks before their signatures discard finger count and separation. */
public final class TouchpadWidgetPatch {
    private static final String WIDGET = "de/esolutions/hmi/widgets/audi/base/widgets/VirtualButton";
    private static final String MODEL = "de/audi/atip/hmi/modelaccess/VirtualButtonModelGUI";
    private static final String EVENT = "Lde/audi/atip/hmi/event/TouchEvent;";
    public static void main(String[] args) throws Exception {
        byte[] input;
        try (JarFile jar = new JarFile(args[0])) { input = TransportDevicePatch.read(jar, WIDGET); }
        TransportDevicePatch.require(TransportDevicePatch.sha(input).equals(
            "0886ac7a2c708e96f983f4ec673c11a2f9dc47bd441cbaf16d218157b46e1f3d"), "Expected MU1316 VirtualButton");
        ClassNode c = new ClassNode();
        new ClassReader(input).accept(c, 0);
        c.version = Opcodes.V1_4;
        int edits = 0;
        for (MethodNode method : c.methods) {
            if (!method.desc.equals("(" + EVENT + ")V") ||
                    !(method.name.equals("touchPadPositionMoved") || method.name.equals("touchPadPressed")
                        || method.name.equals("touchPadReleased"))) continue;
            for (AbstractInsnNode n : method.instructions.toArray()) {
                if (!(n instanceof MethodInsnNode)) continue;
                MethodInsnNode call = (MethodInsnNode)n;
                if (!call.owner.equals(MODEL) || !call.name.equals(method.name)) continue;
                method.instructions.insertBefore(n, new VarInsnNode(Opcodes.ALOAD, 1));
                String desc = "(L" + MODEL + ";" + call.desc.substring(1, call.desc.indexOf(')')) + EVENT + ")V";
                method.instructions.set(n, new MethodInsnNode(Opcodes.INVOKESTATIC,
                    "com/luka/carplay/input/CursorPad", method.name, desc, false));
                edits++;
            }
        }
        TransportDevicePatch.require(edits == 3, "Expected three pad model calls, got " + edits);
        ClassWriter out = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        c.accept(out);
        Path path = Paths.get(args[1], WIDGET + ".class");
        Files.createDirectories(path.getParent());
        Files.write(path, out.toByteArray());
    }
}
