"""Run with python test_prescan.py PATH_TO_PROBE.EXE. Only temporary fixtures are used."""
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
import wave

PROBE = Path(sys.argv.pop(1) if len(sys.argv)>1 and sys.argv[1].endswith(".exe") else "probe.exe").resolve()
FIRST = "TRACK 01 AUDIO\nINDEX 01 00:00:00\n"
WAV = 'FILE "album.wav" WAVE\n'
BIN = 'FILE "album.bin" BINARY\n'

def toc(*addresses):
    n = len(addresses)-1
    return struct.pack(">HBB", 2+len(addresses)*8, 1, n) + b"".join(
        struct.pack(">BBBBI", 0, 0x10, i+1 if i<n else 0xaa, 0, at)
        for i, at in enumerate(addresses))

def full(point, msf, adr=1):
    return bytes([1, adr << 4, 0, point, 0, 0, 0, 0, *msf])

def track(number=2, session=1, start=3200, length=500):
    data = bytearray(36)
    data[1:4] = bytes((34,number,session))
    struct.pack_into(">I",data,8,start)
    struct.pack_into(">I",data,24,length)
    return data

class Review(unittest.TestCase):
    def setUp(self):
        tmp=tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir=Path(tmp.name)
        self.put("album.wav",b"placeholder")  # layout tests inject measured sector counts
        self.put("album.bin",bytes(1500*2352))

    def put(self,name,data):
        (self.dir/name).write_bytes(data)

    def run_probe(self,mode,*args):
        r=subprocess.run([str(PROBE),mode,*map(str,args)],cwd=self.dir,
                         capture_output=True,timeout=12)
        self.assertEqual(r.returncode,0,r.stderr[-500:])
        self.assertIn(b"RESULT ",r.stdout)
        return r.stdout.rsplit(b"RESULT ",1)[1].decode("utf8","replace").strip()

    def layout(self,text,*counts):
        self.put("album.cue",text.encode())
        return self.run_probe("import",*counts)

    def image(self,text):
        self.put("album.cue",(BIN+text).encode())
        return self.run_probe("image")

    def reject(self,actual):
        self.assertTrue(actual.startswith("ERR"),actual)

    def test_single_image_inclusive_end(self):
        self.assertEqual(self.image(FIRST+"TRACK 02 AUDIO\nINDEX 00 00:08:00\nINDEX 01 00:10:00\n"),
                         "OK 1500 1,0,599 2,750,1499")

    def test_absolute_and_relative_msf(self):
        self.assertEqual(self.layout(WAV+FIRST+"TRACK 02 AUDIO\nINDEX 01 00:59:74\n",5000),
                         "OK 5000 1,0,0 2,4499,0")

    def test_generated_and_recorded_gap(self):
        self.assertEqual(self.layout(WAV+FIRST+"TRACK 02 AUDIO\nPREGAP 00:02:00\nINDEX 00 00:08:00\nINDEX 01 00:10:00\n",1500),
                         "OK 1650 1,0,0 2,900,600")

    def test_split_eac(self):
        self.put("two.wav",b"x")
        self.assertEqual(self.layout(WAV+FIRST+'TRACK 02 AUDIO\nINDEX 00 00:08:00\nFILE "two.wav" WAVE\nTRACK 02 AUDIO\nINDEX 01 00:00:00\n',750,600),
                         "OK 1350 1,0,0 2,750,600")

    def test_missing_index(self):
        self.reject(self.image("TRACK 01 AUDIO\n"))
        self.reject(self.layout(WAV+"TRACK 01 AUDIO\n",1500))

    def test_strict_times(self):
        for time in ["00:00:75","00:60:00","00-02-00","00:00:01x","00:00:00 extra","00:00","+1:00:00","-0:00:00","999999999999:00:00"]:
            for which in ("image","import"):
                with self.subTest(time=time,which=which):
                    data="TRACK 01 AUDIO\nINDEX 01 "+time+"\n"
                    self.reject(self.image(data) if which=="image" else self.layout(WAV+data,1500))

    def test_invalid_modes_order_and_duplicates(self):
        for entry in ["TRACK 00 AUDIO\nINDEX 01 00:01:00\n","TRACK 02 NOTAUDIO\nINDEX 01 00:01:00\n",
                      "INDEX 01 00:00:01\n","TRACK 02 AUDIO\nINDEX 00 00:00:00\nINDEX 01 00:03:00\n",
                      "TRACK 02 AUDIO\nINDEX 00 00:03:00\nINDEX 01 00:02:00\n","POSTGAP 00:02:00\n",
                      "TRACK 02 MODE1/2352\nINDEX 01 00:10:00\nTRACK 03 AUDIO\nINDEX 01 00:12:00\n"]:
            with self.subTest(entry=entry):
                self.reject(self.image(FIRST+entry))

    def test_data_trim(self):
        data="TRACK 02 MODE1/2352\nINDEX 00 00:10:00\nINDEX 01 00:12:00\n"
        self.assertEqual(self.image(FIRST+data),"OK 750 1,0,749")
        self.assertEqual(self.layout(WAV+FIRST+BIN+"TRACK 02 MODE1/2352\nINDEX 01 00:00:00\n",750,1500),"OK 750 1,0,0")

    def test_empty_sheet_api(self):
        if os.getenv("SKIP_UNSAFE_BASELINE"):
            self.skipTest("Original resolver calls front() on empty input")
        self.reject(self.run_probe("empty"))

    def test_eof_and_duplicated_gaps(self):
        for extra in ["TRACK 02 AUDIO\nINDEX 01 00:10:00\nPOSTGAP 00:01:00\n",
                      "TRACK 02 AUDIO\nINDEX 00 00:09:00\nINDEX 01 00:08:00\n",
                      "POSTGAP 00:01:00\nPOSTGAP 00:01:00\n",WAV]:
            with self.subTest(extra=extra):
                self.reject(self.layout(WAV+FIRST+extra,750))

    def test_leadout_limit(self):
        self.assertEqual(self.layout(WAV+FIRST,449849),"OK 449849 1,0,0")
        self.reject(self.layout(WAV+FIRST,449850))

    def test_metadata_and_file_validation(self):
        self.reject(self.image("CATALOG 12\n"+FIRST))
        self.reject(self.layout('FILE "album.wav" MP3\n'+FIRST,750))
        self.reject(self.layout('FILE "missing.wav" WAVE\n'+FIRST,750))
        self.reject(self.layout("",750))
        self.reject(self.layout(WAV+FIRST,0))

    def test_unreadable_and_oversized_cue(self):
        self.put("album.cue",b"")
        self.reject(self.run_probe("image"))
        self.put("album.cue",(BIN+FIRST).encode()+b"REM \x00\n")
        self.reject(self.run_probe("image"))
        with (self.dir/"album.cue").open("wb") as f:
            f.write((BIN+FIRST).encode()+b"REM ")
            f.truncate(16*1024*1024+1)
        self.reject(self.run_probe("image"))

    def test_decoder_wait(self):
        for scenario, expected in enumerate(["0 2 0","1 2 1","2 2 1","2 2 1"]):
            with self.subTest(scenario=scenario):
                self.assertEqual(self.run_probe("decoder",scenario),"OK "+expected)

    def test_wav(self):
        for hz,frames,ok in [(44100,588,True),(48000,588,False),(44100,0,False)]:
            with wave.open(str(self.dir/"album.wav"),"wb") as w:
                w.setparams((2,2,hz,0,"NONE",""))
                w.writeframes(bytes(4*frames))
            self.assertEqual(self.run_probe("wav").startswith("OK"),ok)
        self.put("album.wav",b"RIFF")
        self.reject(self.run_probe("wav"))

    def test_offsets_keep_size(self):
        for shift in [-1,0,1,5]:
            original=bytes(range(20))
            self.put("album.bin",original)
            result=self.run_probe("offset",shift)
            if shift==5: self.reject(result)
            else: self.assertEqual(result,"OK")
            expected={-1:bytes(4)+original[:-4],1:original[4:]+bytes(4)}.get(shift,original)
            self.assertEqual((self.dir/"album.bin").read_bytes(),expected)

    def test_toc_and_limit(self):
        self.put("toc0",toc(0,4500,9000))
        self.assertEqual(self.run_probe("toc"),"OK 9000 1 0 0 1,0,4499,0,1 2,4500,8999,4500,1")
        self.put("toc0",toc(*range(0,30000,300)))
        self.assertTrue(self.run_probe("toc").endswith("99,29400,29699,29400,1"))

    def test_toc_rejected(self):
        good=toc(0,4500,9000)
        for data in [good[:-1],good[:4],b"\x00\x02"+good[2:],good[:22]+b"\x03"+good[23:],
                     good[:14]+b"\x01"+good[15:],toc(0,0,9000),toc(5000,4500,9000),toc(0,4500,4500),
                     toc(0,0),toc(0,600000)]:
            with self.subTest(data=data.hex()):
                self.put("toc0",data)
                self.reject(self.run_probe("toc"))

    def test_reuse(self):
        self.put("toc0",toc(0,9000))
        self.assertEqual(self.run_probe("reuse"),"OK 9000 1 0 0 1,0,8999,0,1")

    def test_format2_recovery(self):
        self.put("toc0",toc(0,600000,9000))
        def set_full(entries):
            self.put("toc2",struct.pack(">HBB",2+len(entries),1,1)+entries)
        set_full(full(2,(1,2,0))+full(2,(0,3,0),5))
        self.assertEqual(self.run_probe("toc"),"OK 9000 1 1 1 1,0,4499,0,1 2,4500,8999,4500,1")
        set_full(full(2,(0,1,74)))
        self.reject(self.run_probe("toc"))

    def test_track_command(self):
        self.put("track",track())
        self.assertEqual(self.run_probe("track"),"OK 2 3200 500 1")

    def test_track_rejected(self):
        for data in [track(1),track(session=0),track()[:27],track(length=0),track(start=449999,length=2)]:
            with self.subTest(data=data.hex()):
                self.put("track",data)
                self.reject(self.run_probe("track"))

    def test_tocless_q(self):
        self.assertEqual(self.run_probe("scan"),"OK 1013 1 1 0 1,75,449,0,1 2,600,1012,450,1")

    def test_tocless_metadata_at_old_midpoint(self):
        for adr in (2, 3):
            with self.subTest(adr=adr):
                self.assertEqual(self.run_probe("scan",1032,1012,adr),
                                 "OK 1032 1 1 0 1,75,449,0,1 2,600,1031,450,1")

    def test_tocless_metadata_on_last_sector(self):
        self.assertEqual(self.run_probe("scan",1013,1012,3),
                         "OK 1013 1 1 0 1,75,449,0,1 2,600,1012,450,1")

    def test_tocless_tail_read_hole(self):
        self.assertEqual(self.run_probe("scan",1032,1012,0),
                         "OK 1032 1 1 0 1,75,449,0,1 2,600,1031,450,1")

    def test_tocless_metadata_on_coarse_sample(self):
        self.assertEqual(self.run_probe("scan",1088,1050,2),
                         "OK 1088 1 1 0 1,75,449,0,1 2,600,1087,450,1")

    def test_firmware_capacity(self):
        b=bytearray(34)
        b[1]=32
        b[4]=b[6]=1
        b[16:20]=bytes((0,1,2,0))
        self.put("disc",b)
        self.put("track",track(1,start=0,length=1000))
        self.assertEqual(self.run_probe("firmware"),"OK 1000 1 1 0 1,0,999,0,1")

    def test_discarded_indexes_must_fit_bin(self):
        self.reject(self.image(FIRST+"TRACK 02 MODE1/2352\nINDEX 00 00:10:00\nINDEX 01 00:20:00\n"))
        self.reject(self.image(FIRST+"INDEX 02 00:20:00\n"))

    def test_multisession(self):
        raw=bytearray(toc(0,15000,17500))
        raw[13]=0x14
        self.put("toc0",raw)
        entries=full(1,(0,2,0))+full(0xa2,(1,2,0))+bytes([2])+full(2,(3,22,0))[1:]
        self.put("toc2",struct.pack(">HBB",2+len(entries),1,2)+entries)
        self.assertEqual(self.run_probe("toc"),"OK 17500 2 0 0 1,0,4499,0,1 2,15000,17499,15000,2")

    def test_blank_track(self):
        data=track()
        data[6]=0x40
        self.put("track",data)
        self.reject(self.run_probe("track"))

    def test_partial_sector_bin(self):
        self.put("album.bin",bytes(2353))
        self.reject(self.image(FIRST))
        self.put("album.bin",b"")
        self.reject(self.image(FIRST))


    def test_cancel(self):
        self.put("track",track(1,start=0,length=1000))
        result=self.run_probe("cancel")
        self.reject(result)
        self.assertEqual(result.split()[-1],"2")

if __name__=="__main__":
    unittest.main(verbosity=2)

