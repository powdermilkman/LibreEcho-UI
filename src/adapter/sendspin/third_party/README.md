# Third-party code for the Sendspin companion

- `stb_image.h`: stb_image v2.34 by Sean Barrett, public domain (or MIT, at
  your choice; licence text at the end of the file). From
  https://github.com/nothings/stb at commit
  6b5799bae8a1fe3792691ef4b72ae26434c3e799, unmodified. Used only by
  `cover_palette.h`, built with `STBI_ONLY_JPEG` and no stdio, to read the
  album cover sendspind already receives from Music Assistant.
