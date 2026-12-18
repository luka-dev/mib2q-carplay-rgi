package de.audi.app.ecall.core.eni;

import java.lang.reflect.*;
import java.util.*;
import java.util.concurrent.CountDownLatch;
import de.audi.app.ecall.core.IEcallApplication;
import de.audi.atip.hmi.model.*;
import de.audi.atip.interapp.bap.eni.data.*;

/** Run the stock destination handler against in-memory HMI models. */
public final class StockPopup implements InvocationHandler {
    public final Map<Integer, LabelModel> labels = new HashMap<>();
    public final Map<Integer, ButtonModel> buttons = new HashMap<>();
    public final CountDownLatch shown = new CountDownLatch(1);
    public int removals;
    private DestinationPopupHandler stock;

    public <T> T mock(Class<T> type) {
        return type.cast(Proxy.newProxyInstance(type.getClassLoader(), new Class[]{type}, this));
    }

    public Object invoke(Object proxy, Method method, Object[] args) {
        String key = method.getName();
        if ("getButtonModel".equals(key)) return buttons.get(args[0]);
        if ("getLabelModel".equals(key)) {
            return labels.computeIfAbsent((Integer) args[0], id -> new LabelModel(id));
        }
        if ("showPopup".equals(key)) shown.countDown();
        if ("removePopup".equals(key)) removals++;
        Class<?> type = method.getReturnType();
        if (type.isInterface()) return mock(type);
        if (type == boolean.class) return false;
        if (type == int.class) return 0;
        return null;
    }

    public void init(int id) {
        stock = new DestinationPopupHandler(mock(IEcallApplication.class), "test", id);
    }

    public void update(String name) {
        Address address = new Address.Builder().setStreet("B Street").setCity("B City").build();
        stock.updateDestination(new Destination.Builder().setName(name).setAddress(address).build());
    }
}
