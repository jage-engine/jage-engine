// The one way Java calls back into the engine, in every APK (manual 04, "Java callbacks"): a proxy for interfaces, send for shell listeners.
package io.jage.shell;

import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;

public final class JageCallback implements InvocationHandler {
    // Set by the native side once call is registered, cleared when android_main ends.
    static volatile boolean ready;

    private final long id;

    private JageCallback(long id) {
        this.id = id;
    }

    @Override
    public Object invoke(Object proxy, Method method, Object[] args) {
        if (method.getDeclaringClass() == Object.class) {
            switch (method.getName()) {
                case "equals":
                    return proxy == args[0];
                case "hashCode":
                    return System.identityHashCode(proxy);
                default:
                    return "JageCallback " + id;
            }
        }
        return coerce(ready ? call(id, method.getName(), args) : null, method.getReturnType());
    }

    // For a shell class that extends a Java class (a listener that is no interface) and forwards each method to the engine.
    public static Object send(long id, String method, Object... args) {
        return ready ? call(id, method, args) : null;
    }

    static Object implement(long id, Class<?>[] interfaces, ClassLoader loader) {
        return Proxy.newProxyInstance(loader, interfaces, new JageCallback(id));
    }

    // The engine's answer as the method's return type: the zero value for null, a number widened or narrowed to a primitive.
    static Object coerce(Object value, Class<?> type) {
        if (type == void.class) return null;
        if (!type.isPrimitive()) return value;
        if (type == boolean.class) return value instanceof Boolean ? value : Boolean.FALSE;
        long whole = 0;
        double real = 0;
        if (value instanceof Character) {
            whole = (Character) value;
            real = whole;
        } else if (value instanceof Number) {
            whole = ((Number) value).longValue();
            real = ((Number) value).doubleValue();
        }
        if (type == int.class) return (int) whole;
        if (type == long.class) return whole;
        if (type == float.class) return (float) real;
        if (type == double.class) return real;
        if (type == short.class) return (short) whole;
        if (type == byte.class) return (byte) whole;
        return (char) whole;
    }

    private static native Object call(long id, String method, Object[] args);
}
