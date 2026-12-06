# Test pictures

Crops and reductions of two photographs taken aboard the International
Space Station, which as works of NASA are in the public domain:

    iss030e122639   aurora over the Earth, Expedition 30
    iss042e297200   Soyuz and Progress docked, aurora below, Expedition 42

(the NEF files of rawpy's test suite, developed by
`bench/fetch_photos.py`). Made with Pillow, Lanczos, JPEG quality 92
with full-resolution colour:

    iss_aurora.jpg        the first, whole, 768 x 510
    iss_clouds.jpg        its clouds and aurora, 1536 x 1024 from (600, 250), halved
    iss_station.jpg       the second, whole, 768 x 512
    iss_soyuz.jpg         its Soyuz, 1280 x 854 from (780, 1650), halved: lettering, flags
    iss_station_1920.jpg  the second at 1920 x 1279: the test video clips and the demo

The gate (`tests/verify.py`) codes these four and three pictures it draws
itself; `tests/baseline.json` holds what they came to.
