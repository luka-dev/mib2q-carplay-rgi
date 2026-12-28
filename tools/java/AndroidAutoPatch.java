import java.nio.file.*;
import java.util.jar.JarFile;
import org.objectweb.asm.*;
import org.objectweb.asm.tree.*;

/** Call com.luka.carplay.aa.AaBridge at the end of two stock Android Auto constructors:
 *  AndroidAuto2ListenerDistributor (listen to the phone) and AndroidAuto2NavHandler (subscribe
 *  to its next-turn data).  Nothing else in the two classes changes. */
public final class AndroidAutoPatch {
    private static final String DIR = "de/audi/app/terminalmode/smartphone/androidauto2/";
    static final String DISTRIBUTOR = DIR + "AndroidAuto2ListenerDistributor";
    static final String NAV_HANDLER = DIR + "nav/AndroidAuto2NavHandler";
    private static final String BRIDGE = "com/luka/carplay/aa/AaBridge";
    private static final String CONTEXT = "Lde/audi/app/terminalmode/IContext;";
    private static final String DSI = "Lorg/dsi/ifc/androidauto2/DSIAndroidAuto2;";

    /* US MU1316, EU MU1329 and CN MU1003 carry the same two classes. */
    private static final String DISTRIBUTOR_SHA256 = "fe512c158974f34c8aa5b765f399231ce119334a026b08ad53ac6fe64ec760bf";
    private static final String NAV_HANDLER_SHA256 = "39f2d7390a992bef85b3ae13c8c4bfc7968d8c193769583e7abb6dbbaf1e1b6a";

    private static AbstractInsnNode[] hook(String name) {
        return name.equals(DISTRIBUTOR)
            ? new AbstractInsnNode[] {
                new VarInsnNode(Opcodes.ALOAD, 0),
                new VarInsnNode(Opcodes.ALOAD, 1),
                new MethodInsnNode(Opcodes.INVOKESTATIC, BRIDGE, "attach", "(L" + DISTRIBUTOR + ";" + CONTEXT + ")V", false)}
            : new AbstractInsnNode[] {
                new VarInsnNode(Opcodes.ALOAD, 2),
                new MethodInsnNode(Opcodes.INVOKESTATIC, BRIDGE, "subscribeNavigation", "(" + DSI + ")V", false)};
    }

    private static ClassNode read(byte[] bytes) {
        ClassNode c = new ClassNode();
        new ClassReader(bytes).accept(c, 0);
        c.version = Opcodes.V1_4;
        return c;
    }

    private static byte[] write(ClassNode c) {
        ClassWriter out = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        c.accept(out);
        return out.toByteArray();
    }

    /** The one constructor and its one RETURN. */
    private static AbstractInsnNode end(ClassNode c, MethodNode[] constructor) {
        AbstractInsnNode end = null;
        for (MethodNode m : c.methods) {
            if (!m.name.equals("<init>")) continue;
            TransportDevicePatch.require(constructor[0] == null, "Second constructor in " + c.name);
            constructor[0] = m;
            for (AbstractInsnNode n : m.instructions.toArray()) {
                if (n.getOpcode() != Opcodes.RETURN) continue;
                TransportDevicePatch.require(end == null, "Second RETURN in " + c.name);
                end = n;
            }
        }
        TransportDevicePatch.require(end != null, "No constructor RETURN in " + c.name);
        return end;
    }

    static byte[] patch(String name, byte[] input) throws Exception {
        String hash = TransportDevicePatch.sha(input);
        TransportDevicePatch.require(hash.equals(name.equals(DISTRIBUTOR) ? DISTRIBUTOR_SHA256 : NAV_HANDLER_SHA256),
            "Unrecognized " + name + " class sha256=" + hash);
        ClassNode c = read(input);
        TransportDevicePatch.require(c.name.equals(name), "Wrong class name " + c.name);
        MethodNode[] constructor = new MethodNode[1];
        AbstractInsnNode end = end(c, constructor);
        for (AbstractInsnNode n : hook(name)) constructor[0].instructions.insertBefore(end, n);
        byte[] result = write(c);
        verifyPreserved(name, input, result);
        return result;
    }

    /** Without the hook the output is the input. */
    static void verifyPreserved(String name, byte[] input, byte[] output) {
        ClassNode changed = read(output);
        MethodNode[] constructor = new MethodNode[1];
        AbstractInsnNode end = end(changed, constructor);
        AbstractInsnNode[] hook = hook(name);
        for (int i = hook.length - 1; i >= 0; i--) {
            AbstractInsnNode n = end.getPrevious();
            while (n.getOpcode() < 0) n = n.getPrevious();
            TransportDevicePatch.require(n.getOpcode() == hook[i].getOpcode(), "Unexpected hook in " + name);
            constructor[0].instructions.remove(n);
        }
        TransportDevicePatch.require(java.util.Arrays.equals(write(read(input)), write(changed)),
            "Unexpected bytecode drift in " + name);
    }

    public static void main(String[] args) throws Exception {
        TransportDevicePatch.require(args.length == 2, "usage: AndroidAutoPatch stock.jar output-classes");
        try (JarFile jar = new JarFile(args[0])) {
            for (String name : new String[] {DISTRIBUTOR, NAV_HANDLER}) {
                byte[] bytes = patch(name, TransportDevicePatch.read(jar, name));
                Path output = Paths.get(args[1], name + ".class");
                Files.createDirectories(output.getParent());
                Files.write(output, bytes);
                System.out.println("Android Auto hook: " + name + " sha256=" + TransportDevicePatch.sha(bytes));
            }
        }
    }
}
