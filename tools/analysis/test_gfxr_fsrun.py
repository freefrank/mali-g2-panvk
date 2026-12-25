import json
from pathlib import Path
import tempfile
import unittest

from gfxr_fsrun import prepare


class DispatchDump(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        self.manifest = root / "sample_dr.json"
        self.dest = root / "case"
        for name, value in (("after", b"ab"), ("before", b"cd"), ("ubo", b"ef")):
            (root / (name + ".bin")).write_bytes(value)
        self.output = dict(type="VK_DESCRIPTOR_TYPE_STORAGE_IMAGE", set=0, binding=1,
                           imageId=4, arrayIndex=0, extent=[2, 1, 1], layers=1, sampleCount=1,
                           imageType="VK_IMAGE_TYPE_2D", format="VK_FORMAT_R8_UNORM",
                           subresources=[dict(aspect="COLOR", mipLevel=0, depth=0, arrayLayer=0,
                                              dimensions=[2, 1, 1], size=2, beforeSize=2,
                                              file="/old/after.bin", beforeFile="/old/before.bin")])
        self.ubo = dict(type="VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER", set=1, binding=1,
                        arrayIndex=0, offset=16, size=2, file="ubo.bin")
        self.cmd = dict(dispatchIndex=20, descriptors=dict(compute=[self.output, self.ubo]),
                        parameters=dict(dispatchType="vkCmdDispatch", groupCountX=1,
                                        groupCountY=1, groupCountZ=1))

    def stage(self, *others, **options):
        opts = dict(DumpBeforeCommand=True, DumpAllDescriptors=True, DumpRawImages=True,
                    BinaryFileCompressionType="None")
        data = [dict(header=dict(DumpResourcesOptions=opts)), dict(dispatchCommands=[self.cmd, *others])]
        self.manifest.write_text(json.dumps(data))
        prepare(self.manifest, 20, self.dest, **options)

    def test_sampled_depth_array(self):
        (self.manifest.parent / "depth.bin").write_bytes(b"12345678")
        depth = dict(self.output["subresources"][0], aspect="DEPTH", size=8, file="depth.bin")
        stencil = dict(depth, aspect="STENCIL", size=2, file="before.bin")
        image = dict(self.output, type="VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE", binding=10,
                     imageId=5, layers=3, format="VK_FORMAT_D32_SFLOAT_S8_UINT",
                     subresources=[stencil, depth])
        self.cmd["descriptors"]["compute"].append(image)
        with self.assertRaisesRegex(ValueError, "first-layer"):
            self.stage(depth=["s0b10"])
        with self.assertRaisesRegex(ValueError, "--depth"):
            self.stage(first_layer=["s0b10"])
        opts = dict(depth=["s0b10"], first_layer=["s0b10"])
        depth["arrayLayer"] = 1
        with self.assertRaisesRegex(ValueError, "layer zero"):
            self.stage(**opts)
        depth["arrayLayer"] = 0
        image["subresources"].append(depth)
        with self.assertRaisesRegex(ValueError, "one subresource"):
            self.stage(**opts)
        image["subresources"].pop()
        self.stage(**opts)
        self.assertEqual((self.dest / "s0b10.bin").read_bytes(), b"12345678")
        env = (self.dest / "env.sh").read_text()
        self.assertIn("FSRUN_FIRST_LAYER_s0b10=1", env)
        self.assertIn("FSRUN_TEX_FORMAT_s0b10=126", env)

    def test_reject_unmatched_image_options(self):
        with self.assertRaisesRegex(ValueError, "Missing sampled images"):
            self.stage(first_layer=["s0b10"])
        with self.assertRaisesRegex(ValueError, "sampled D32"):
            self.stage(depth=["s0b1"])
        with self.assertRaisesRegex(ValueError, "sampled image array"):
            self.stage(first_layer=["s0b1"])
        self.assertFalse(self.dest.exists())

    def test_buffer_results_and_reset(self):
        self.ubo.update(type="VK_DESCRIPTOR_TYPE_STORAGE_BUFFER", beforeFile="before.bin", bufferId=7)
        second = dict(self.ubo, binding=4, bufferId=8, file="before.bin")
        self.cmd["descriptors"]["compute"] = [self.ubo, second]
        self.stage(buffer_output="s1b1")
        self.assertEqual((self.dest / "reference.bin").read_bytes(), b"ef")
        self.assertEqual((self.dest / "reference-s1b4.bin").read_bytes(), b"cd")
        self.assertEqual((self.dest / "s1b1.bin").read_bytes(), b"cd")
        env = (self.dest / "env.sh").read_text()
        self.assertIn("FSRUN_RESET_s1b1=1", env)
        self.assertNotIn("FSRUN_RESET_s1b4", env)
        self.assertIn("FSRUN_OUTPUT=s1b1", env)

    def test_buffer_selection_guards(self):
        self.ubo.update(type="VK_DESCRIPTOR_TYPE_STORAGE_BUFFER", beforeFile="before.bin", bufferId=7)
        with self.assertRaisesRegex(ValueError, "Mixed"):
            self.stage(buffer_output="s1b1")
        self.cmd["descriptors"]["compute"] = [self.ubo]
        with self.assertRaisesRegex(ValueError, "Missing storage buffer"):
            self.stage(buffer_output="s0b1")
        self.cmd["descriptors"]["compute"].append(dict(self.ubo, binding=3))
        with self.assertRaisesRegex(ValueError, "aliased"):
            self.stage(buffer_output="s1b1")
        self.assertFalse(self.dest.exists())

    def test_storage_and_sliced_ubo(self):
        self.stage()
        self.assertEqual((self.dest / "reference.bin").read_bytes(), b"ab")
        self.assertEqual((self.dest / "s0b1.bin").read_bytes(), b"cd")
        self.assertEqual((self.dest / "s1b1.bin").read_bytes(), b"ef")
        env = (self.dest / "env.sh").read_text()
        self.assertIn("FSRUN_GROUPS=1x1", env)
        self.assertIn("TARGET_W=2", env)

    def test_reject_short_input(self):
        self.ubo["size"] = 3
        with self.assertRaises(ValueError):
            self.stage()
        self.assertFalse(self.dest.exists())

    def test_indirect_with_unchanged_storage_buffer(self):
        self.cmd["parameters"].update(dispatchType="vkCmdDispatchIndirect", groupCountX=1220)
        self.ubo.update(type="VK_DESCRIPTOR_TYPE_STORAGE_BUFFER", beforeFile="before.bin")
        (self.manifest.parent / "ubo.bin").write_bytes(b"cd")
        self.stage()
        env = (self.dest / "env.sh").read_text()
        self.assertIn("FSRUN_GROUPS=1220x1", env)
        self.assertIn("FSRUN_SSBO_s1b1=s1b1.bin", env)
        self.assertEqual((self.dest / "s1b1.bin").read_bytes(), b"cd")

    def test_reject_modified_storage_buffer(self):
        self.ubo.update(type="VK_DESCRIPTOR_TYPE_STORAGE_BUFFER", beforeFile="before.bin")
        with self.assertRaisesRegex(ValueError, "modified storage buffer"):
            self.stage()
        self.assertFalse(self.dest.exists())

    def test_reject_reused_buffer_dump(self):
        with self.assertRaisesRegex(ValueError, "export this dispatch separately"):
            self.stage(dict(self.cmd, dispatchIndex=21))
        self.assertFalse(self.dest.exists())

    def test_two_storage_extents(self):
        second = dict(self.output, binding=2, imageId=5, extent=[1, 2, 1],
                      subresources=[dict(self.output["subresources"][0], dimensions=[1, 2, 1])])
        self.cmd["descriptors"]["compute"].append(second)
        self.stage()
        self.assertEqual((self.dest / "reference-s0b2.bin").read_bytes(), b"ab")
        env = (self.dest / "env.sh").read_text()
        self.assertIn("FSRUN_OUTPUT=s0b1", env)
        self.assertIn("FSRUN_TEX_SIZE_s0b2=1x2", env)

    def test_reject_partial_subresource(self):
        self.output["subresources"][0]["mipLevel"] = 1
        with self.assertRaises(ValueError):
            self.stage()
        self.assertFalse(self.dest.exists())


class DrawDump(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.dest = self.root / "case"
        for name, data in (("rt", b"rgba"), ("a", b"1234"), ("b", b"5678"), ("noise", b"pq")):
            (self.root / f"{name}.bin").write_bytes(data)
        pixel = dict(aspect="COLOR", dimensions=[1, 1, 1], mipLevel=0, arrayLayer=0,
                     depth=0, size=4, file="rt.bin")
        self.rt = dict(imageId=1, format="VK_FORMAT_R8G8B8A8_SRGB", extent=[1, 1, 1],
                       imageType="VK_IMAGE_TYPE_2D", levels=1, layers=1, sampleCount=4,
                       location=0, subresources=[pixel])
        self.ssbo = dict(type="VK_DESCRIPTOR_TYPE_STORAGE_BUFFER", set=0, binding=15,
                         bufferId=4, arrayIndex=0, file="a.bin", size=4)
        self.noise = dict(type="VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE", set=0, binding=14,
                          imageId=2, arrayIndex=0, format="VK_FORMAT_R8_UNORM",
                          extent=[2, 1, 1], imageType="VK_IMAGE_TYPE_2D", levels=2,
                          layers=1, sampleCount=1, subresources=[
                              dict(pixel, mipLevel=1, size=1, file="unused.bin"),
                              dict(pixel, dimensions=[2, 1, 1], size=2, file="noise.bin")])
        self.lut = dict(self.noise, binding=16, imageId=3, imageType="VK_IMAGE_TYPE_3D",
                        format="VK_FORMAT_E5B9G9R9_UFLOAT_PACK32", extent=[1, 1, 2], levels=1,
                        subresources=[dict(pixel, dimensions=[1, 1, 2], depth=1, file="b.bin"),
                                      dict(pixel, dimensions=[1, 1, 2], file="a.bin")])
        desc = [self.ssbo, self.noise, self.lut]
        self.cmd = dict(drawIndex=10, colorAttachments=[self.rt],
                        descriptors=dict(fragment=desc, vertex=desc),
                        parameters=dict(drawCallType="vkCmdDraw", vertexCount=3,
                                        instanceCount=1, firstVertex=0, firstInstance=0))

    def stage(self, **options):
        opts = dict(DumpBeforeCommand=True, DumpAllDescriptors=True, DumpRawImages=True,
                    DumpAllImageSubresources=True, BinaryFileCompressionType="None")
        manifest = self.root / "sample_dr.json"
        manifest.write_text(json.dumps([dict(header=dict(DumpResourcesOptions=opts)),
                                        dict(drawCallCommands=[self.cmd])]))
        defaults = dict(draw=True, read_only_ssbo=["s0b15"], mip_zero=["s0b14"])
        prepare(manifest, 10, self.dest, **(defaults | options))

    def test_resolved_draw_with_volume_and_mip_zero(self):
        self.stage()
        self.assertEqual((self.dest / "reference.bin").read_bytes(), b"rgba")
        self.assertEqual((self.dest / "s0b15.bin").read_bytes(), b"1234")
        self.assertEqual((self.dest / "s0b16.bin").read_bytes(), b"12345678")
        self.assertEqual((self.dest / "s0b14.bin").read_bytes(), b"pq")
        env = (self.dest / "env.sh").read_text()
        for item in ("TARGET_W=1", "TARGET_H=1", "TARGET_FORMAT=43", "FSRUN_SAMPLES=4",
                     "FSRUN_TEX_FORMAT_s0b16=123", "FSRUN_TEX_SIZE_s0b16=1x1x2",
                     "FSRUN_TEX_FILE_s0b16=s0b16.bin", "FSRUN_SSBO_s0b15=s0b15.bin"):
            self.assertIn(f"export {item}\n", env)
        self.assertNotIn("FSRUN_GROUPS", env)

    def test_require_per_binding_confirmation(self):
        with self.assertRaisesRegex(ValueError, "--read-only-ssbo"):
            self.stage(read_only_ssbo=[])
        with self.assertRaisesRegex(ValueError, "--mip-zero"):
            self.stage(mip_zero=[])
        with self.assertRaisesRegex(ValueError, "Unmatched"):
            self.stage(mip_zero=["s0b14", "s0b16"])
        with self.assertRaisesRegex(ValueError, "Unmatched"):
            self.stage(read_only_ssbo=["s0b15", "s0b16"])
        with self.assertRaisesRegex(ValueError, "require --draw"):
            self.stage(draw=False)
        with self.assertRaisesRegex(ValueError, "dispatch-only"):
            self.stage(buffer_output="s0b15")
        self.ssbo["beforeFile"] = "b.bin"
        with self.assertRaisesRegex(ValueError, "modified storage buffer"):
            self.stage()
        self.assertFalse(self.dest.exists())

    def test_reject_invalid_volume(self):
        last, first = self.lut["subresources"]
        for slices in ([first], [first, first], [first, dict(last, depth=2)],
                       [first, dict(last, dimensions=[1, 1, 1])], [first, dict(last, size=8)],
                       [first, dict(last, mipLevel=1)], [first, dict(last, arrayLayer=1)]):
            with self.subTest(slices=slices), self.assertRaisesRegex(ValueError, "3D slices"):
                self.lut["subresources"] = slices
                self.stage()
        self.lut["subresources"] = [first, dict(last, file="noise.bin")]
        with self.assertRaisesRegex(ValueError, "Invalid raw resource"):
            self.stage()
        self.assertFalse(self.dest.exists())

    def test_reject_other_draws_and_stages(self):
        params = self.cmd["parameters"]
        for update in (dict(drawCallType="vkCmdDrawIndexed"), dict(instanceCount=2),
                       dict(vertexCount=6), dict(firstInstance=1), dict(firstVertex=1)):
            with self.subTest(update=update), self.assertRaisesRegex(ValueError, "triangle"):
                self.cmd["parameters"] = dict(params, **update)
                self.stage()
        self.cmd["parameters"] = params
        self.cmd["descriptors"]["vertex"] = [self.ssbo]
        with self.assertRaisesRegex(ValueError, "fragment descriptors"):
            self.stage()
        del self.cmd["descriptors"]["vertex"]
        self.lut["type"] = "VK_DESCRIPTOR_TYPE_STORAGE_IMAGE"
        with self.assertRaisesRegex(ValueError, "unsupported descriptor"):
            self.stage()
        self.assertFalse(self.dest.exists())

    def test_reject_incompatible_target(self):
        for targets in ([], [self.rt, self.rt], [dict(self.rt, location=1)],
                        [dict(self.rt, layers=2)], [dict(self.rt, sampleCount=3)],
                        [dict(self.rt, imageId=2)]):
            with self.subTest(targets=targets), self.assertRaises(ValueError):
                self.cmd["colorAttachments"] = targets
                self.stage()
        self.cmd["colorAttachments"] = [self.rt]
        self.rt["subresources"][0]["size"] = 16
        with self.assertRaisesRegex(ValueError, "resolved color"):
            self.stage()
        self.assertFalse(self.dest.exists())


if __name__ == "__main__":
    unittest.main()
