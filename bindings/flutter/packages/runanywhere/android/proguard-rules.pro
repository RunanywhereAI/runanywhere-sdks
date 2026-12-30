# RunAnywhere SDK ProGuard Rules
# Keep native method signatures
-keepclasseswithmembernames class * {
    native <methods>;
}

# Keep RunAnywhere plugin classes
-keep class ai.runanywhere.sdk.** { *; }

# okhttp_transport_adapter.cpp resolves this exact transport class, methods,
# response types, and backing fields with FindClass/GetStaticMethodID/GetFieldID.
-keep,allowoptimization class com.runanywhere.sdk.httptransport.OkHttpHttpTransport {
    public static com.runanywhere.sdk.httptransport.OkHttpHttpTransport$HttpResponse executeRequest(java.lang.String, java.lang.String, java.lang.String[], byte[], long, boolean);
    public static com.runanywhere.sdk.httptransport.OkHttpHttpTransport$StreamResponse executeStreamingRequest(java.lang.String, java.lang.String, java.lang.String[], byte[], long, long, long, boolean);
    public static com.runanywhere.sdk.httptransport.OkHttpHttpTransport$StreamResponse executeResumeRequest(java.lang.String, java.lang.String, java.lang.String[], byte[], long, long, long, long, boolean);
    private static native boolean deliverChunkNative(long, long, byte[], int, long, long);
}

-keep,allowoptimization class com.runanywhere.sdk.httptransport.OkHttpHttpTransport$HttpResponse {
    int statusCode;
    java.lang.String[] headers;
    byte[] bodyBytes;
    java.lang.String errorMessage;
    boolean cancelled;
}

-keep,allowoptimization class com.runanywhere.sdk.httptransport.OkHttpHttpTransport$StreamResponse {
    int statusCode;
    java.lang.String[] headers;
    java.lang.String errorMessage;
    boolean cancelled;
}

# These exact native declarations bind to exported long-form JNI symbols in
# commons' okhttp_transport_adapter.cpp.
-keep,allowoptimization class com.runanywhere.sdk.native.bridge.RunAnywhereBridge {
    public static native int racHttpTransportRegisterOkHttp();
    public static native int racHttpTransportUnregisterOkHttp();
}
