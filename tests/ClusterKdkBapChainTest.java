import com.luka.carplay.cluster.ClusterLayerController;
import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.core.AltScreenModule;
import com.luka.carplay.rgd.GatedCombiService;
import com.luka.carplay.framework.Log;
import de.audi.tghu.navi.app.cluster.AltScreenCombiBAPListener;
import de.audi.tghu.navi.app.cluster.ClusterService;
import de.audi.atip.interapp.combi.bap.navi.CombiBAPServiceNavi;
import de.audi.atip.mmicombi.IViewSizeManager;
import de.audi.tghu.fwhmi.IDisplayManagerKombiControl;
import java.lang.reflect.*;
import sun.misc.Unsafe;

/** Real patched listener -> stock MU1316 super -> real RG gate -> Status sink.
 * Checks layer ordering at the exact outgoing acknowledgement boundary. */
public final class ClusterKdkBapChainTest {
    public static final class Service extends ClusterService {
        Service() { super(null,null,null,null,null,null); }
        public void setSupplementaryMap(int view, boolean visible) { }
        public void showKombiMap(boolean visible) { }
    }
    static void set(Object object,String name,Object value) throws Exception {
        for(Class c=object.getClass();c!=null;c=c.getSuperclass()) {
            try {Field f=c.getDeclaredField(name);f.setAccessible(true);f.set(object,value);return;}
            catch(NoSuchFieldException e) { }
        }
        throw new NoSuchFieldException(name);
    }
    static Object get(Object object,String name) throws Exception {
        Field f=object.getClass().getDeclaredField(name);f.setAccessible(true);return f.get(object);
    }
    static void expectMap(CarplayBus bus,int count,int generation,int visible) throws Exception {
        ClusterKdkSyncTest.check(((Integer)get(bus,"writeCount")).intValue()==count,"unexpected map traffic");
        if(count==0) return;
        Object pending=((Object[])get(bus,"writeQueue"))[count-1];
        byte[] frame=(byte[])get(pending,"packet");
        ClusterKdkSyncTest.check(((Integer)get(pending,"generation")).intValue()==generation &&
            ((Integer)get(pending,"type")).intValue()==CarplayBus.CMD_ALT_MAP_VISIBLE &&
            frame.length==CarplayBus.HEADER_SIZE+1 && frame[CarplayBus.HEADER_SIZE]==visible,"wrong LVDS report");
    }
    public static void main(String[] args) throws Exception {
        Log.setLevel(-1);
        Field uf=Unsafe.class.getDeclaredField("theUnsafe");uf.setAccessible(true);
        Unsafe u=(Unsafe)uf.get(null);
        final ClusterKdkSyncTest capture=new ClusterKdkSyncTest();
        IDisplayManagerKombiControl dm=(IDisplayManagerKombiControl)Proxy.newProxyInstance(
            ClusterKdkBapChainTest.class.getClassLoader(),new Class[]{IDisplayManagerKombiControl.class},capture);
        ClusterKdkSyncTest.field("platformSupported",Boolean.TRUE);
        ClusterKdkSyncTest.field("connected",Boolean.TRUE);ClusterKdkSyncTest.field("navActive",Boolean.TRUE);
        ClusterLayerController.bind(dm,1);
        ClusterLayerController.apply(dm,1,null,false,0,true);
        final int[] acknowledgements={0,0};
        final CarplayBus bus=CarplayBus.getInstance();
        final AltScreenModule module=new AltScreenModule();
        set(bus,"running",Boolean.TRUE);
        set(bus,"out",new java.io.ByteArrayOutputStream());
        set(bus,"connectionGeneration",Integer.valueOf(1));
        module.onFrame(CarplayBus.EVT_ALT_MAP_SUB,CarplayBus.FLAG_STICKY,new byte[0],0);
        expectMap(bus,0,0,0); // No stock Status yet.
        set(bus,"connectionGeneration",Integer.valueOf(2)); // Hook without the opt-in.
        final Field state=AltScreenModule.class.getDeclaredField("mapVisibility");state.setAccessible(true);
        CombiBAPServiceNavi sink=(CombiBAPServiceNavi)Proxy.newProxyInstance(
            ClusterKdkBapChainTest.class.getClassLoader(),new Class[]{CombiBAPServiceNavi.class},new InvocationHandler(){
                public Object invoke(Object p,Method m,Object[] a) throws Exception {
                    if(m.getName().equals("updateMapVisibility")) {
                        ClusterKdkSyncTest.check(state.getInt(null)==(((Boolean)a[0]).booleanValue()?1:0),
                            "main LVDS state must match stock Status");
                        boolean visible=((Boolean)a[1]).booleanValue();
                        ClusterKdkSyncTest.check(capture.opacity(98)==(visible?100:0),"Status sent before layer visibility applied");
                        acknowledgements[0]++;
                    }
                    if(m.getName().equals("updateMapPresentation")) {
                        boolean popup=((Boolean)a[0]).booleanValue();
                        ClusterKdkSyncTest.check(ClusterLayerController.maneuverViewport()[2]==(popup?210:328),"Status sent before VC stage applied");
                        acknowledgements[1]++;
                    }
                    return null;
                }
            });
        GatedCombiService gate=new GatedCombiService(sink);gate.setRouteGuidanceBlocked(true);
        AltScreenCombiBAPListener listener=(AltScreenCombiBAPListener)u.allocateInstance(AltScreenCombiBAPListener.class);
        Constructor log=Class.forName("com.luka.carplay.rgd.BAPBridge$SilentLogChannel").getDeclaredConstructor();log.setAccessible(true);
        set(listener,"logChannel",log.newInstance());set(listener,"combiservice",gate);
        set(listener,"clusterservice",u.allocateInstance(Service.class));
        set(listener,"viewSizeManagerFPK",Proxy.newProxyInstance(ClusterKdkBapChainTest.class.getClassLoader(),
            new Class[]{IViewSizeManager.class},new InvocationHandler(){
                public Object invoke(Object p,Method m,Object[] a) {return null;}
            }));
        listener.setMapPresentation(true,false,false);
        listener.setMapVisibility(false,true);capture.visible(100,0,100);
        listener.setMapVisibility(false,false);capture.visible(0,0,0);
        listener.setMapPresentation(false,false,false);capture.visible(0,0,0);
        listener.setMapVisibility(false,true);capture.visible(100,100,0);
        listener.setMapVisibility(false,true);capture.visible(100,100,0);
        // Internal stock changes bypass setMapVisibility(boolean, boolean).
        listener.setSupplementaryMapVisibility(false,true);capture.visible(0,0,0);
        listener.setMapVisibility(false,true,true);capture.visible(100,100,0);
        listener.setMapVisibility(true,false);capture.visible(0,0,0);
        listener.setMapVisibility(true,true);capture.visible(100,100,0);
        ClusterKdkSyncTest.check(acknowledgements[0]==8 && acknowledgements[1]==2,"stock Status acknowledgements lost through RG gate");
        expectMap(bus,0,0,0);
        ClusterKdkSyncTest.check(((byte[][])get(bus,"stickyOutbound"))[CarplayBus.CMD_ALT_MAP_VISIBLE]==null,
            "map must not replay to an unsubscribed hook");
        module.onFrame(CarplayBus.EVT_ALT_MAP_SUB,CarplayBus.FLAG_STICKY,new byte[] {1},1);
        expectMap(bus,0,0,0);
        module.onFrame(CarplayBus.EVT_ALT_MAP_SUB,CarplayBus.FLAG_STICKY|CarplayBus.FLAG_REPLAY,new byte[0],0);
        expectMap(bus,1,2,1);
        listener.setMapVisibility(false,true);
        expectMap(bus,2,2,0);
        set(bus,"connectionGeneration",Integer.valueOf(3));
        listener.setMapVisibility(true,false);
        expectMap(bus,2,2,0);
        module.onFrame(CarplayBus.EVT_ALT_MAP_SUB,CarplayBus.FLAG_STICKY,new byte[0],0);
        expectMap(bus,3,3,1);
        System.out.println("ClusterKdkBapChainTest: stock listener + RG gate, apply-before-Status, duplicate requests PASS");
    }
}
