# C, SDL and Android load these classes and methods by name. Keep the full
# interface (including non-native methods called from C) while letting R8
# optimize their bodies and remove diagnostics in the player variant.
-keep,allowoptimization class com.mp6.game.** { *; }
-keep,allowoptimization class org.libsdl.app.** { *; }

-assumenosideeffects class android.util.Log {
    public static int v(...);
    public static int d(...);
    public static int i(...);
    public static int w(...);
    public static int e(...);
    public static java.lang.String getStackTraceString(java.lang.Throwable);
}
-assumenosideeffects class java.lang.Throwable {
    public void printStackTrace();
}
