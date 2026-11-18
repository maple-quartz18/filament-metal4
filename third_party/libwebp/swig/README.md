# SWIG bindings

## Building

### Python SWIG bindings:

```shell
 $ python setup.py build_ext
 $ python setup.py install --prefix=pylocal
```

Example usage:

```python
import glob
import sys
sys.path.append(glob.glob('pylocal/lib/python*/site-packages')[0])

from com.google.webp import libwebp
print "libwebp decoder version: %x" % libwebp.WebPGetDecoderVersion()

print "libwebp attributes:"
for attr in dir(libwebp): print attr
```
