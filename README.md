# HDF5Loader
Loader plugins for [HDF5](https://en.wikipedia.org/wiki/Hierarchical_Data_Format) based formats such as 10X, TOME and H5AD.

This repo currently builds three plugins:
- H510XLoader
- H5ADLoader
- TOMELoader

## HDF5 dependency
With the migration to vcpkg[^1] the required version of the HDF5 lib has a patched portfile in the ManiVaultStudio/mv-vcpkg-registry. The patched port file ensures that a static library is supplied. The central vcpkg-configuration.json in ManiVaultStudio/github-actions points to this version of HDF5. 

[^1]: <small>Footnote:- Previous HDF5 dependency handling <small>
  By default, a pre-built HDF5 library was downloaded from the LKEB artifactory during cmake's configuration step.
  On Linux a certificate was needed for this to work: `sudo ./cmake/install-lkeb-artifactory-cert.sh`.
  You can also install HDF5 with [vcpkg](https://github.com/microsoft/vcpkg) and use `-DCMAKE_TOOLCHAIN_FILE="[YOURPATHTO]/vcpkg/scripts/buildsystems/vcpkg.cmake" -DVCPKG_TARGET_TRIPLET=x64-windows-static-md` to point to your vcpkg installation:
    ```bash
    ./vcpkg install hdf5[cpp,zlib,hl]:x64-windows-static-md
    ```
    Depending on the OS the `VCPKG_TARGET_TRIPLET` varied, e.g. for linux nothing was specifed since it automatically builds static libraries.
    If not providing a vcpkg toolchain file but setting `USE_HDF5_ARTIFACTORY_LIBS` to `OFF`, cmake will automatically download hdf5 [form it's GitHub repo](https://github.com/HDFGroup/hdf5) and build it locally
    
  </small></small>
