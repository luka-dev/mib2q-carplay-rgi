import java.nio.file.*;
import java.util.*;
import java.util.jar.JarFile;
import org.objectweb.asm.*;
import org.objectweb.asm.tree.*;

/**
 * Instruments DomainHandler and DomainHandler$Domain so the first cold-boot Media 0xd00 wait
 * reissues DSIStartup.startDomain on the stock waiting thread under DOMAIN_SYNCER.
 *
 * All other domain starts take the unmodified stock waitForStartFinished(int) path.
 */
public final class DomainStartPatch {
    private static final String HANDLER = "de/audi/atip/startup/DomainHandler";
    private static final String DOMAIN = "de/audi/atip/startup/DomainHandler$Domain";
    private static final String HOOKS = "com/luka/carplay/core/StartupDomainRetry";
    private static final String DSI = "org/dsi/ifc/startup/DSIStartup";
    private static final String DSI_DESC = "L" + DSI + ";";
    private static final String HOOKS_DESC = "L" + HOOKS + ";";
    private static final String WAIT_ORIG_DESC = "(I)Z";
    private static final String WAIT_PLAN_DESC = "(I" + HOOKS_DESC + ")Z";

    private static final String OUTER_US_SHA =
        "90b6dd1992bf79b1ee011eb43476696c8b7308fdeaeaa03071550409ff261354";
    private static final String INNER_US_SHA =
        "596d02c23acb145563fd65ad3556ffbb76580b576e6d934c0e68d5aa00e27512";
    private static final String OUTER_CN13_SHA =
        "9ee7bf34dad4215ba9a47afdfe153c6b36a4777d9a787d777c4ec7163deef3de";
    private static final String INNER_CN13_SHA =
        "17b4ab541b3f0803aa53a34df056d13b536bb488b449fcdbab87c1391aa1f763";

    private static boolean isMethodInsn(AbstractInsnNode n, int opcode, String owner, String name, String desc) {
        if (n == null || n.getOpcode() != opcode) return false;
        MethodInsnNode m = (MethodInsnNode) n;
        return m.owner.equals(owner) && m.name.equals(name) && m.desc.equals(desc);
    }

    private static boolean isFieldInsn(AbstractInsnNode n, int opcode, String owner, String name, String desc) {
        if (n == null || n.getOpcode() != opcode) return false;
        FieldInsnNode f = (FieldInsnNode) n;
        return f.owner.equals(owner) && f.name.equals(name) && f.desc.equals(desc);
    }

    private static boolean isVarInsn(AbstractInsnNode n, int opcode, int var) {
        return n != null && n.getOpcode() == opcode && ((VarInsnNode) n).var == var;
    }

    private static AbstractInsnNode prevReal(AbstractInsnNode n) {
        AbstractInsnNode p = n == null ? null : n.getPrevious();
        while (p != null && (p.getType() == AbstractInsnNode.LINE || p.getType() == AbstractInsnNode.LABEL
                || p.getType() == AbstractInsnNode.FRAME)) {
            p = p.getPrevious();
        }
        return p;
    }

    private static MethodNode cloneMethod(MethodNode src, String newDesc) {
        MethodNode dst = new MethodNode(src.access, src.name, newDesc, null,
            src.exceptions == null ? null : src.exceptions.toArray(new String[0]));
        Map<LabelNode, LabelNode> labels = new HashMap<>();
        for (AbstractInsnNode n = src.instructions.getFirst(); n != null; n = n.getNext()) {
            if (n instanceof LabelNode) {
                labels.put((LabelNode) n, new LabelNode());
            }
        }
        for (AbstractInsnNode n = src.instructions.getFirst(); n != null; n = n.getNext()) {
            dst.instructions.add(n.clone(labels));
        }
        if (src.tryCatchBlocks != null) {
            for (TryCatchBlockNode tcb : src.tryCatchBlocks) {
                dst.tryCatchBlocks.add(new TryCatchBlockNode(
                    labels.get(tcb.start), labels.get(tcb.end), labels.get(tcb.handler), tcb.type));
            }
        }
        dst.maxStack = src.maxStack;
        dst.maxLocals = src.maxLocals;
        return dst;
    }

    private static ClassNode patchOuter(byte[] input) {
        ClassNode c = new ClassNode();
        new ClassReader(input).accept(c, 0);
        c.version = Opcodes.V1_4;

        // Ensure cross-thread visibility when setDSI/initDSI updates dsiProvider outside DOMAIN_SYNCER.
        int volatileFields = 0;
        for (FieldNode f : c.fields) {
            if (f.name.equals("dsiProvider") && f.desc.equals(DSI_DESC)) {
                f.access |= Opcodes.ACC_VOLATILE;
                volatileFields++;
            }
        }
        TransportDevicePatch.require(volatileFields == 1, "Expected 1 dsiProvider field, got " + volatileFields);

        int methodHits = 0;
        for (MethodNode m : c.methods) {
            if (!m.name.equals("doStartDomain") || !m.desc.equals("(II)I")) continue;
            methodHits++;

            int planSlot = m.maxLocals;
            int providerSlot = m.maxLocals + 1;

            // Initialize planSlot = null at entry so the dsiProvider == null branch stays valid.
            InsnList init = new InsnList();
            init.add(new InsnNode(Opcodes.ACONST_NULL));
            init.add(new VarInsnNode(Opcodes.ASTORE, planSlot));
            m.instructions.insert(init);

            int startCalls = 0;
            int waitCalls = 0;
            for (AbstractInsnNode n : m.instructions.toArray()) {
                if (isMethodInsn(n, Opcodes.INVOKEINTERFACE, DSI, "startDomain", "(II)V")) {
                    // Verify exact stock pattern: getfield dsiProvider; iload 1; iload 2; invokeinterface startDomain
                    AbstractInsnNode p2 = prevReal(n);
                    AbstractInsnNode p1 = prevReal(p2);
                    AbstractInsnNode gf = prevReal(p1);
                    TransportDevicePatch.require(
                        isVarInsn(p2, Opcodes.ILOAD, 2)
                        && isVarInsn(p1, Opcodes.ILOAD, 1)
                        && isFieldInsn(gf, Opcodes.GETFIELD, HANDLER, "dsiProvider", DSI_DESC),
                        "Unexpected bytecode before DSIStartup.startDomain");

                    // Capture the exact provider instance passed to startDomain.
                    InsnList cap = new InsnList();
                    cap.add(new InsnNode(Opcodes.DUP));
                    cap.add(new VarInsnNode(Opcodes.ASTORE, providerSlot));
                    m.instructions.insert(gf, cap);

                    // Create retry plan only after the stock startDomain call succeeds.
                    InsnList begin = new InsnList();
                    begin.add(new VarInsnNode(Opcodes.ALOAD, 0));
                    begin.add(new VarInsnNode(Opcodes.ALOAD, providerSlot));
                    begin.add(new VarInsnNode(Opcodes.ILOAD, 1));
                    begin.add(new VarInsnNode(Opcodes.ILOAD, 2));
                    begin.add(new MethodInsnNode(Opcodes.INVOKESTATIC, HOOKS, "begin",
                        "(L" + HANDLER + ";" + DSI_DESC + "II)" + HOOKS_DESC, false));
                    begin.add(new VarInsnNode(Opcodes.ASTORE, planSlot));
                    m.instructions.insert(n, begin);
                    startCalls++;
                } else if (isMethodInsn(n, Opcodes.INVOKEVIRTUAL, DOMAIN, "waitForStartFinished", WAIT_ORIG_DESC)) {
                    // Null plan takes the unmodified stock waitForStartFinished(int) call.
                    LabelNode stockWait = new LabelNode();
                    LabelNode afterWait = new LabelNode();
                    InsnList branch = new InsnList();
                    branch.add(new VarInsnNode(Opcodes.ALOAD, planSlot));
                    branch.add(new JumpInsnNode(Opcodes.IFNULL, stockWait));
                    branch.add(new VarInsnNode(Opcodes.ALOAD, planSlot));
                    branch.add(new MethodInsnNode(Opcodes.INVOKEVIRTUAL, DOMAIN,
                        "waitForStartFinished", WAIT_PLAN_DESC, false));
                    branch.add(new JumpInsnNode(Opcodes.GOTO, afterWait));
                    branch.add(stockWait);
                    m.instructions.insertBefore(n, branch);
                    m.instructions.insert(n, afterWait);
                    waitCalls++;
                }
            }
            TransportDevicePatch.require(startCalls == 1, "Expected 1 startDomain call, got " + startCalls);
            TransportDevicePatch.require(waitCalls == 1, "Expected 1 waitForStartFinished call, got " + waitCalls);
        }
        TransportDevicePatch.require(methodHits == 1, "Expected 1 doStartDomain method, got " + methodHits);
        return c;
    }

    private static ClassNode patchInner(byte[] input) {
        ClassNode c = new ClassNode();
        new ClassReader(input).accept(c, 0);
        c.version = Opcodes.V1_4;

        // Ensure cross-thread visibility when Domain.disable() clears enabled outside DOMAIN_SYNCER.
        int volatileFields = 0;
        for (FieldNode f : c.fields) {
            if (f.name.equals("enabled") && f.desc.equals("Z")) {
                f.access |= Opcodes.ACC_VOLATILE;
                volatileFields++;
            }
        }
        TransportDevicePatch.require(volatileFields == 1, "Expected 1 enabled field, got " + volatileFields);

        MethodNode origWait = null;
        for (MethodNode m : c.methods) {
            if (m.name.equals("waitForStartFinished") && m.desc.equals(WAIT_ORIG_DESC)) {
                TransportDevicePatch.require(origWait == null, "Duplicate waitForStartFinished");
                origWait = m;
            }
        }
        TransportDevicePatch.require(origWait != null, "Missing waitForStartFinished(I)Z");

        MethodNode cloned = cloneMethod(origWait, WAIT_PLAN_DESC);
        int planSlot = origWait.maxLocals;
        TransportDevicePatch.require(planSlot >= 7, "Unexpected waitForStartFinished maxLocals=" + planSlot);

        // Move arg 2 (plan) out of slot 2 before stock `lstore_2` stores the monotonic deadline there.
        InsnList prologue = new InsnList();
        prologue.add(new VarInsnNode(Opcodes.ALOAD, 2));
        prologue.add(new VarInsnNode(Opcodes.ASTORE, planSlot));
        cloned.instructions.insert(prologue);

        int objectWaits = 0;
        int monotonicCalls = 0;
        int deadlineStores = 0;
        int failedChecks = 0;
        int updatedChecks = 0;
        for (AbstractInsnNode n : cloned.instructions.toArray()) {
            if (isMethodInsn(n, Opcodes.INVOKEINTERFACE,
                    "de/audi/atip/base/IFrameworkAccess", "getMonotonicTime", "()J")) {
                monotonicCalls++;
            } else if (isVarInsn(n, Opcodes.LSTORE, 2)) {
                deadlineStores++;
            } else if (isMethodInsn(n, Opcodes.INVOKESTATIC, HANDLER, "isFailed", "(I)Z")) {
                failedChecks++;
            } else if (isMethodInsn(n, Opcodes.INVOKEVIRTUAL, DOMAIN, "isUpdated", "(I)Z")) {
                updatedChecks++;
            } else if (isMethodInsn(n, Opcodes.INVOKEVIRTUAL, "java/lang/Object", "wait", "(J)V")) {
                InsnList repl = new InsnList();
                repl.add(new VarInsnNode(Opcodes.ALOAD, planSlot));
                repl.add(new VarInsnNode(Opcodes.LLOAD, 2));
                repl.add(new VarInsnNode(Opcodes.ALOAD, 0));
                repl.add(new FieldInsnNode(Opcodes.GETFIELD, DOMAIN, "updated", "I"));
                repl.add(new VarInsnNode(Opcodes.ALOAD, 0));
                repl.add(new FieldInsnNode(Opcodes.GETFIELD, DOMAIN, "enabled", "Z"));
                repl.add(new MethodInsnNode(Opcodes.INVOKESTATIC, HOOKS, "waitOrRetry",
                    "(Ljava/lang/Object;J" + HOOKS_DESC + "JIZ)V", false));
                cloned.instructions.insertBefore(n, repl);
                cloned.instructions.remove(n);
                objectWaits++;
            }
        }
        TransportDevicePatch.require(objectWaits == 1, "Expected 1 Object.wait(J)V, got " + objectWaits);
        TransportDevicePatch.require(monotonicCalls == 2, "Expected 2 getMonotonicTime calls, got " + monotonicCalls);
        TransportDevicePatch.require(deadlineStores == 1, "Expected 1 deadline lstore_2, got " + deadlineStores);
        TransportDevicePatch.require(failedChecks == 2, "Expected 2 isFailed checks, got " + failedChecks);
        TransportDevicePatch.require(updatedChecks == 2, "Expected 2 isUpdated checks, got " + updatedChecks);

        c.methods.add(cloned);
        return c;
    }

    public static void main(String[] args) throws Exception {
        byte[] outerBytes;
        byte[] innerBytes;
        try (JarFile jar = new JarFile(args[0])) {
            outerBytes = TransportDevicePatch.read(jar, HANDLER);
            innerBytes = TransportDevicePatch.read(jar, DOMAIN);
        }
        String outerHash = TransportDevicePatch.sha(outerBytes);
        String innerHash = TransportDevicePatch.sha(innerBytes);
        boolean matchedPair =
            (outerHash.equals(OUTER_US_SHA) && innerHash.equals(INNER_US_SHA))
            || (outerHash.equals(OUTER_CN13_SHA) && innerHash.equals(INNER_CN13_SHA));
        TransportDevicePatch.require(matchedPair,
            "Unrecognized DomainHandler/Domain sha256 pair outer=" + outerHash + " inner=" + innerHash);

        ClassNode outer = patchOuter(outerBytes);
        ClassNode inner = patchInner(innerBytes);

        ClassWriter outOuter = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        outer.accept(outOuter);
        Path outerPath = Paths.get(args[1], HANDLER + ".class");
        Files.createDirectories(outerPath.getParent());
        Files.write(outerPath, outOuter.toByteArray());

        ClassWriter outInner = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        inner.accept(outInner);
        Path innerPath = Paths.get(args[1], DOMAIN + ".class");
        Files.write(innerPath, outInner.toByteArray());
    }
}
