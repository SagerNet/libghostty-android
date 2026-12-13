-keepclasseswithmembers,includedescriptorclasses class io.github.sagernet.libghostty.** {
    native <methods>;
}
-keepclasseswithmembers class io.github.sagernet.libghostty.** {
    *** onNative*(...);
}
