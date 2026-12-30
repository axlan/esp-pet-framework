# espet

Set up, configure and update `esp_pet` devices. See the
[main README](../README.md).

```python
from espet import Device, resolve

lamp = Device(resolve("my-lamp").host)
lamp.set_config({"level": 80})
lamp.cmd("identify")  # if the app has registered this command
```
