-keepclasseswithmembers,includedescriptorclasses class io.github.sagernet.libghostty.** {
    native <methods>;
}
-keepclasseswithmembers class io.github.sagernet.libghostty.** {
    *** onNative*(...);
}
-keep class io.github.sagernet.libghostty.SelectionRange {
    <init>(int, int, int, int);
}
