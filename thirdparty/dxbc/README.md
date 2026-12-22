This GitHub repo hosts the files for running DXVK's shader translation independently of DXVK.

Please check out the original project:
https://github.com/doitsujin/dxvk

Changed for Bloodframe: `DxbcOptions::min16Float` translates the operations that a shader marks as `min16float`
to 16-bit arithmetic. Without the option the output is the same as before.
