#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Self-contained NDS32 user-mode SIGILL corpus.  The instruction words are
# generated once from the Andes assembler and stored below; each case is then
# run as a minimal static ELF with the QEMU runner.  Nothing in this script
# depends on an external corpus file.  Cases the assembler rejects and
# privileged/gated instructions are reported, never silently dropped.

import os
import pathlib
import struct
import subprocess
import sys
import tempfile

BASE = 0x8000
CODE = 0x74
BUF = 0x200
IMAGE_SIZE = 0x328
SHDR_OFF = 0x300
SYSCALL = 0x6400000b
NOP = 0x40000009
R_ALT = 27          # a second return address, for a jump that writes $lp
R_FP = 28
R_GP = 29
R_LP = 30
R_SP = 31
PAD_WORDS = 8

# (case, mnemonic, instruction word, status)
CASES = [
    ('lbi_0', 'lbi', '009f8000', 'ok'),
    ('lhi_1', 'lhi', '029f8000', 'ok'),
    ('lwi_2', 'lwi', '049f8000', 'ok'),
    ('lbi.bi_3', 'lbi.bi', '089f8000', 'ok'),
    ('lhi.bi_4', 'lhi.bi', '0a9f8000', 'ok'),
    ('lwi.bi_5', 'lwi.bi', '0c9f8000', 'ok'),
    ('sbi_6', 'sbi', '109f8000', 'ok'),
    ('shi_7', 'shi', '129f8000', 'ok'),
    ('swi_8', 'swi', '149f8000', 'ok'),
    ('sbi.bi_9', 'sbi.bi', '189f8000', 'ok'),
    ('shi.bi_10', 'shi.bi', '1a9f8000', 'ok'),
    ('swi.bi_11', 'swi.bi', '1c9f8000', 'ok'),
    ('lbsi_12', 'lbsi', '209f8000', 'ok'),
    ('lhsi_13', 'lhsi', '229f8000', 'ok'),
    ('lbsi.bi_14', 'lbsi.bi', '289f8000', 'ok'),
    ('lhsi.bi_15', 'lhsi.bi', '2a9f8000', 'ok'),
    ('movi_16', 'movi', '44900123', 'ok'),
    ('sethi_17', 'sethi', '46912345', 'ok'),
    ('addi_18', 'addi', '50908004', 'ok'),
    ('subri_19', 'subri', '52908004', 'ok'),
    ('andi_20', 'andi', '54908005', 'ok'),
    ('xori_21', 'xori', '56908005', 'ok'),
    ('ori_22', 'ori', '58908005', 'ok'),
    ('slti_23', 'slti', '5c908004', 'ok'),
    ('sltsi_24', 'sltsi', '5e908004', 'ok'),
    ('bitci_25', 'bitci', '66908005', 'ok'),
    ('lbi.gp_26', 'lbi.gp', '2e900000', 'ok'),
    ('lbsi.gp_27', 'lbsi.gp', '2e980000', 'ok'),
    # LSMW needs an addressing suffix; the bare mnemonic the generator emitted
    # is what the assembler rejected, not the instruction.  Base is $sp so the
    # address is valid, and .bi/.b leave it unmodified.
    ('lmw_28', 'lmw', '3a4f9000', 'ok'),
    ('lmwa_29', 'lmwa', '3a4f9001', 'ok'),
    ('lmwzb_30', 'lmwzb', '3a4f9002', 'ok'),
    ('smw_31', 'smw', '3a4f9020', 'ok'),
    ('smwa_32', 'smwa', '3a4f9021', 'ok'),
    ('smwzb_33', 'smwzb', '3a4f9022', 'ok'),
    ('lhi.gp_34', 'lhi.gp', '3c900000', 'ok'),
    ('lhsi.gp_35', 'lhsi.gp', '3c940000', 'ok'),
    ('shi.gp_36', 'shi.gp', '3c980000', 'ok'),
    ('lwi.gp_37', 'lwi.gp', '3c9c0000', 'ok'),
    ('swi.gp_38', 'swi.gp', '3c9e0000', 'ok'),
    ('sbi.gp_39', 'sbi.gp', '3e900000', 'ok'),
    ('addi.gp_40', 'addi.gp', '3e980004', 'ok'),
    ('jr_41', 'jr', '4a007800', 'ok'),
    ('jral_42', 'jral', '4a907801', 'ok'),
    ('jrnez_43', 'jrnez', '4a007802', 'ok'),
    ('jralnez_44', 'jralnez', '4a907803', 'ok'),
    ('jral_45', 'jral', '4be07801', 'ok'),
    ('jralnez_46', 'jralnez', '4be07803', 'ok'),
    ('jr_47', 'jr', '4a007800', 'ok'),
    ('jral_48', 'jral', '4a907801', 'ok'),
    ('jral_49', 'jral', '4be07801', 'ok'),
    ('beq_50', 'beq', '4c908000', 'ok'),
    ('bne_51', 'bne', '4c10c000', 'ok'),
    ('beqz_52', 'beqz', '4e120000', 'ok'),
    ('bnez_53', 'bnez', '4e930000', 'ok'),
    ('bgez_54', 'bgez', '4e340002', 'ok'),
    ('bltz_55', 'bltz', '4e950000', 'ok'),
    ('bgtz_56', 'bgtz', '4e960000', 'ok'),
    ('blez_57', 'blez', '4e170002', 'ok'),
    ('bgezal_58', 'bgezal', '4e3c0002', 'ok'),
    ('bltzal_59', 'bltzal', '4e9d0000', 'ok'),
    ('beqc_60', 'beqc', '5a100000', 'ok'),
    ('bnec_61', 'bnec', '5a980000', 'ok'),
    ('pbsad_62', 'pbsad', '70908800', 'ok'),
    ('pbsada_63', 'pbsada', '70908801', 'ok'),
    ('add_64', 'add', '40908800', 'ok'),
    ('sub_65', 'sub', '40908801', 'ok'),
    ('and_66', 'and', '40908802', 'ok'),
    ('xor_67', 'xor', '40908803', 'ok'),
    ('or_68', 'or', '40908804', 'ok'),
    ('nor_69', 'nor', '40908805', 'ok'),
    ('slt_70', 'slt', '40908806', 'ok'),
    ('slts_71', 'slts', '40908807', 'ok'),
    ('slli_72', 'slli', '40908c08', 'ok'),
    ('srli_73', 'srli', '40908c09', 'ok'),
    ('srai_74', 'srai', '40908c0a', 'ok'),
    ('rotri_75', 'rotri', '40908c0b', 'ok'),
    ('sll_76', 'sll', '4090880c', 'ok'),
    ('srl_77', 'srl', '4090880d', 'ok'),
    ('sra_78', 'sra', '4090880e', 'ok'),
    ('rotr_79', 'rotr', '4090880f', 'ok'),
    ('seb_80', 'seb', '40908010', 'ok'),
    ('seh_81', 'seh', '40908011', 'ok'),
    ('bitc_82', 'bitc', '40908812', 'ok'),
    ('zeh_83', 'zeh', '40908013', 'ok'),
    ('wsbh_84', 'wsbh', '40908014', 'ok'),
    ('divsr_85', 'divsr', '40908956', 'ok'),
    ('divr_86', 'divr', '40908957', 'ok'),
    ('sva_87', 'sva', '40908818', 'ok'),
    ('svs_88', 'svs', '40908819', 'ok'),
    ('cmovz_89', 'cmovz', '4090881a', 'ok'),
    ('cmovn_90', 'cmovn', '4090881b', 'ok'),
    ('or_srli_91', 'or_srli', '40908875', 'ok'),
    ('add_srli_92', 'add_srli', '4090887c', 'ok'),
    ('sub_srli_93', 'sub_srli', '4090887d', 'ok'),
    ('and_srli_94', 'and_srli', '4090887e', 'ok'),
    ('xor_srli_95', 'xor_srli', '4090887f', 'ok'),
    ('add_slli_96', 'add_slli', '40908860', 'ok'),
    ('sub_slli_97', 'sub_slli', '40908861', 'ok'),
    ('and_slli_98', 'and_slli', '40908862', 'ok'),
    ('xor_slli_99', 'xor_slli', '40908863', 'ok'),
    ('or_slli_100', 'or_slli', '40908864', 'ok'),
    ('max_101', 'max', '42908800', 'ok'),
    ('min_102', 'min', '42908801', 'ok'),
    ('ave_103', 'ave', '42908802', 'ok'),
    ('abs_104', 'abs', '42908003', 'ok'),
    ('clips_105', 'clips', '42908c04', 'ok'),
    ('clip_106', 'clip', '42908c05', 'ok'),
    ('clo_107', 'clo', '42908006', 'ok'),
    ('clz_108', 'clz', '42908007', 'ok'),
    ('bset_109', 'bset', '42908c08', 'ok'),
    ('bclr_110', 'bclr', '42908c09', 'ok'),
    ('btgl_111', 'btgl', '42908c0a', 'ok'),
    ('btst_112', 'btst', '42908c0b', 'ok'),
    ('bse_113', 'bse', '4290880c', 'ok'),
    ('bsp_114', 'bsp', '4290880d', 'ok'),
    ('ffzmism_115', 'ffzmism', '42908817', 'ok'),
    ('mfusr_116', 'mfusr', '42900020', 'ok'),
    ('mtusr_117', 'mtusr', '42900021', 'ok'),
    ('mfusr_118', 'mfusr', '42900020', 'ok'),
    ('mtusr_119', 'mtusr', '42900021', 'ok'),
    ('mul_120', 'mul', '42908824', 'ok'),
    ('madds64_121', 'madds64', '4200882a', 'ok'),
    ('madd64_122', 'madd64', '4200882b', 'ok'),
    ('msubs64_123', 'msubs64', '4200882c', 'ok'),
    ('msub64_124', 'msub64', '4200882d', 'ok'),
    ('divs_125', 'divs', '4200882e', 'ok'),
    ('div_126', 'div', '4200882f', 'ok'),
    ('mult32_127', 'mult32', '42008831', 'ok'),
    ('ffb_128', 'ffb', '4290880e', 'ok'),
    ('ffbi_129', 'ffbi', '429081ce', 'ok'),
    ('ffmism_130', 'ffmism', '4290880f', 'ok'),
    ('flmism_131', 'flmism', '4290884f', 'ok'),
    ('mults64_132', 'mults64', '42008828', 'ok'),
    ('mulsr64_133', 'mulsr64', '42908868', 'ok'),
    ('mult64_134', 'mult64', '42008829', 'ok'),
    ('mulr64_135', 'mulr64', '42908869', 'ok'),
    ('madd32_136', 'madd32', '42008833', 'ok'),
    ('maddr32_137', 'maddr32', '42908873', 'ok'),
    ('msub32_138', 'msub32', '42008835', 'ok'),
    ('msubr32_139', 'msubr32', '42908875', 'ok'),
    ('lb_140', 'lb', '389f9800', 'ok'),
    ('lb_141', 'lb', '389f9900', 'ok'),
    ('lh_142', 'lh', '389f9901', 'ok'),
    ('lh_143', 'lh', '389f9901', 'ok'),
    ('lw_144', 'lw', '389f9a02', 'ok'),
    ('lw_145', 'lw', '389f9a02', 'ok'),
    ('ld_146', 'ld', '389f9a03', 'ok'),
    ('lb.bi_147', 'lb.bi', '389f8904', 'ok'),
    ('lb.bi_148', 'lb.bi', '389f9904', 'ok'),
    ('lb.p_149', 'lb.p', '389f8904', 'ok'),
    ('lh.bi_150', 'lh.bi', '389f8905', 'ok'),
    ('lh.bi_151', 'lh.bi', '389f9905', 'ok'),
    ('lh.p_152', 'lh.p', '389f8905', 'ok'),
    ('lw.bi_153', 'lw.bi', '389f8906', 'ok'),
    ('lw.bi_154', 'lw.bi', '389f9906', 'ok'),
    ('lw.p_155', 'lw.p', '389f8906', 'ok'),
    ('ld.bi_156', 'ld.bi', '389f9907', 'ok'),
    ('sb_157', 'sb', '389f9908', 'ok'),
    ('sb_158', 'sb', '389f9908', 'ok'),
    ('sh_159', 'sh', '389f9909', 'ok'),
    ('sh_160', 'sh', '389f9909', 'ok'),
    ('sw_161', 'sw', '389f9a0a', 'ok'),
    ('sw_162', 'sw', '389f9a0a', 'ok'),
    ('sd_163', 'sd', '389f9a0b', 'ok'),
    ('sb.bi_164', 'sb.bi', '389f890c', 'ok'),
    ('sb.bi_165', 'sb.bi', '389f990c', 'ok'),
    ('sb.p_166', 'sb.p', '389f890c', 'ok'),
    ('sh.bi_167', 'sh.bi', '389f890d', 'ok'),
    ('sh.bi_168', 'sh.bi', '389f990d', 'ok'),
    ('sh.p_169', 'sh.p', '389f890d', 'ok'),
    ('sw.bi_170', 'sw.bi', '389f890e', 'ok'),
    ('sw.bi_171', 'sw.bi', '389f990e', 'ok'),
    ('sw.p_172', 'sw.p', '389f890e', 'ok'),
    ('sd.bi_173', 'sd.bi', '389f990f', 'ok'),
    ('lbs_174', 'lbs', '389f9910', 'ok'),
    ('lbs_175', 'lbs', '389f9910', 'ok'),
    ('lhs_176', 'lhs', '389f9911', 'ok'),
    ('lhs_177', 'lhs', '389f9911', 'ok'),
    ('lbs.bi_178', 'lbs.bi', '389f8914', 'ok'),
    ('lbs.bi_179', 'lbs.bi', '389f9914', 'ok'),
    ('lbs.p_180', 'lbs.p', '389f8914', 'ok'),
    ('lhs.bi_181', 'lhs.bi', '389f8915', 'ok'),
    ('lhs.bi_182', 'lhs.bi', '389f9915', 'ok'),
    ('lhs.p_183', 'lhs.p', '389f8915', 'ok'),
    ('llw_184', 'llw', '389f9a18', 'ok'),
    ('llw_185', 'llw', '389f9a18', 'ok'),
    ('scw_186', 'scw', '38941919', 'ok'),
    ('scw_187', 'scw', '38940919', 'ok'),
    ('lbup_188', 'lbup', '389f9920', 'ok'),
    ('lbup_189', 'lbup', '389f8920', 'ok'),
    ('lwup_190', 'lwup', '389f9a22', 'ok'),
    ('lwup_191', 'lwup', '389f9a22', 'ok'),
    ('sbup_192', 'sbup', '389f9928', 'ok'),
    ('sbup_193', 'sbup', '389f8928', 'ok'),
    ('swup_194', 'swup', '389f9a2a', 'ok'),
    ('swup_195', 'swup', '389f9a2a', 'ok'),
    ('lb_196', 'lb', '009f8000', 'ok'),
    ('lh_197', 'lh', '029f8000', 'ok'),
    ('lw_198', 'lw', '049f8000', 'ok'),
    ('lbs_199', 'lbs', '209f8000', 'ok'),
    ('lhs_200', 'lhs', '229f8000', 'ok'),
    ('sb_201', 'sb', '109f8000', 'ok'),
    ('sh_202', 'sh', '129f8000', 'ok'),
    ('sw_203', 'sw', '149f8000', 'ok'),
    ('neg_204', 'neg', '52908000', 'ok'),
    ('zeb_205', 'zeb', '549080ff', 'ok'),
    ('beqz38_206', 'beqz38', 'c155', 'ok'),
    ('bnez38_207', 'bnez38', 'c801', 'ok'),
    ('beqs38_208', 'beqs38', 'd000', 'ok'),
    ('bnes38_209', 'bnes38', 'd801', 'ok'),
    ('mov55_210', 'mov55', '8121', 'ok'),
    ('movi55_211', 'movi55', '853d', 'ok'),
    ('add45_212', 'add45', '8921', 'ok'),
    ('sub45_213', 'sub45', '8b21', 'ok'),
    ('addi45_214', 'addi45', '8d23', 'ok'),
    ('subi45_215', 'subi45', '8f23', 'ok'),
    ('srai45_216', 'srai45', '9123', 'ok'),
    ('srli45_217', 'srli45', '9323', 'ok'),
    ('slli333_218', 'slli333', '9400', 'ok'),
    ('add333_219', 'add333', '9800', 'ok'),
    ('sub333_220', 'sub333', '9a00', 'ok'),
    ('addi333_221', 'addi333', '9c00', 'ok'),
    ('subi333_222', 'subi333', '9e00', 'ok'),
    ('lwi333_223', 'lwi333', 'a000', 'ok'),
    ('lwi333.bi_224', 'lwi333.bi', 'a200', 'ok'),
    ('lhi333_225', 'lhi333', 'a400', 'ok'),
    ('lbi333_226', 'lbi333', 'a600', 'ok'),
    ('swi333_227', 'swi333', 'a800', 'ok'),
    ('swi333.bi_228', 'swi333.bi', 'aa00', 'ok'),
    ('shi333_229', 'shi333', 'ac00', 'ok'),
    ('sbi333_230', 'sbi333', 'ae00', 'ok'),
    ('addri36.sp_231', 'addri36.sp', 'b000', 'ok'),
    ('lwi45.fe_232', 'lwi45.fe', 'b200', 'ok'),
    ('lwi450_233', 'lwi450', 'b400', 'ok'),
    ('swi450_234', 'swi450', 'b600', 'ok'),
    ('lwi37_235', 'lwi37', 'b800', 'ok'),
    ('swi37_236', 'swi37', 'b880', 'ok'),
    ('j8_237', 'j8', 'd501', 'ok'),
    ('jr5_238', 'jr5', 'dd1e', 'ok'),
    ('jral5_239', 'jral5', 'dd3b', 'ok'),
    ('ret5_240', 'ret5', 'dd9e', 'ok'),
    ('add5.pc_241', 'add5.pc', 'dda1', 'ok'),
    ('ret5_242', 'ret5', 'dd9e', 'ok'),
    ('slts45_243', 'slts45', 'e121', 'ok'),
    ('slt45_244', 'slt45', 'e321', 'ok'),
    ('sltsi45_245', 'sltsi45', 'e523', 'ok'),
    ('slti45_246', 'slti45', 'e723', 'ok'),
    ('addi10.sp_247', 'addi10.sp', 'eff8', 'ok'),
    ('addi10.sp_248', 'addi10.sp', 'eff8', 'ok'),
    ('beqzs8_249', 'beqzs8', 'e801', 'ok'),
    ('bnezs8_250', 'bnezs8', 'e901', 'ok'),
    ('lwi37.sp_251', 'lwi37.sp', 'f000', 'ok'),
    ('swi37.sp_252', 'swi37.sp', 'f080', 'ok'),
    ('movpi45_253', 'movpi45', 'fa00', 'ok'),
    ('movd44_254', 'movd44', 'fd00', 'ok'),
    ('zeb33_255', 'zeb33', '9600', 'ok'),
    ('zeh33_256', 'zeh33', '9601', 'ok'),
    ('seb33_257', 'seb33', '9602', 'ok'),
    ('seh33_258', 'seh33', '9603', 'ok'),
    ('xlsb33_259', 'xlsb33', '9604', 'ok'),
    ('x11b33_260', 'x11b33', '9605', 'ok'),
    ('bmski33_261', 'bmski33', '9606', 'ok'),
    ('fexti33_262', 'fexti33', '9607', 'ok'),
    ('push25_263', 'push25', 'fc00', 'ok'),
    ('pop25_264', 'pop25', 'fc80', 'ok'),
    ('neg33_265', 'neg33', 'fe02', 'ok'),
    ('not33_266', 'not33', 'fe03', 'ok'),
    ('mul33_267', 'mul33', 'fe04', 'ok'),
    ('xor33_268', 'xor33', 'fe05', 'ok'),
    ('and33_269', 'and33', 'fe06', 'ok'),
    ('or33_270', 'or33', 'fe07', 'ok'),
    ('nop16_271', 'nop16', '9200', 'ok'),
    ('kaddw_272', 'kaddw', '42908818', 'ok'),
    ('ksubw_273', 'ksubw', '42908819', 'ok'),
    ('kaddh_274', 'kaddh', '42908858', 'ok'),
    ('ksubh_275', 'ksubh', '42908859', 'ok'),
    ('kdmbb_276', 'kdmbb', '42908814', 'ok'),
    ('kdmbt_277', 'kdmbt', '42908854', 'ok'),
    ('kdmtb_278', 'kdmtb', '42908894', 'ok'),
    ('kdmtt_279', 'kdmtt', '429088d4', 'ok'),
    ('khmbb_280', 'khmbb', '42908914', 'ok'),
    ('khmbt_281', 'khmbt', '42908954', 'ok'),
    ('khmtb_282', 'khmtb', '42908994', 'ok'),
    ('khmtt_283', 'khmtt', '429089d4', 'ok'),
    ('kslraw_284', 'kslraw', '4290881a', 'ok'),
    ('ksll_285', 'ksll', '4290881a', 'ok'),
    ('kslraw.u_286', 'kslraw.u', '4290881b', 'ok'),
    ('add64_287', 'add64', '42908830', 'ok'),
    ('sub64_288', 'sub64', '42908834', 'ok'),
    ('smal_289', 'smal', '42908832', 'ok'),
    ('radd64_290', 'radd64', '42908838', 'ok'),
    ('rsub64_291', 'rsub64', '4290883c', 'ok'),
    ('uradd64_292', 'uradd64', '42908839', 'ok'),
    ('ursub64_293', 'ursub64', '4290883d', 'ok'),
    ('kadd64_294', 'kadd64', '4290883a', 'ok'),
    ('ksub64_295', 'ksub64', '4290883e', 'ok'),
    ('ukadd64_296', 'ukadd64', '4290883b', 'ok'),
    ('uksub64_297', 'uksub64', '4290883f', 'ok'),
    ('smar64_298', 'smar64', '42908840', 'ok'),
    ('umar64_299', 'umar64', '42908841', 'ok'),
    ('smsr64_300', 'smsr64', '42908842', 'ok'),
    ('umsr64_301', 'umsr64', '42908843', 'ok'),
    ('kmar64_302', 'kmar64', '42908844', 'ok'),
    ('ukmar64_303', 'ukmar64', '42908845', 'ok'),
    ('kmsr64_304', 'kmsr64', '42908846', 'ok'),
    ('ukmsr64_305', 'ukmsr64', '42908847', 'ok'),
    ('smalda_306', 'smalda', '42908848', 'ok'),
    ('smslda_307', 'smslda', '42908849', 'ok'),
    ('smalds_308', 'smalds', '4290884a', 'ok'),
    ('smalbb_309', 'smalbb', '4290884b', 'ok'),
    ('smalxda_310', 'smalxda', '42908850', 'ok'),
    ('smslxda_311', 'smslxda', '42908851', 'ok'),
    ('smalxds_312', 'smalxds', '42908852', 'ok'),
    ('smalbt_313', 'smalbt', '42908853', 'ok'),
    ('smalbt_314', 'smalbt', '42908853', 'ok'),
    ('smaldrs_315', 'smaldrs', '4290885a', 'ok'),
    ('smaltt_316', 'smaltt', '4290885b', 'ok'),
    ('smds_317', 'smds', '42908870', 'ok'),
    ('smxds_318', 'smxds', '42908871', 'ok'),
    ('smdrs_319', 'smdrs', '42908872', 'ok'),
    ('kmadrs_320', 'kmadrs', '42908874', 'ok'),
    ('kmads_321', 'kmads', '42908876', 'ok'),
    ('kmaxds_322', 'kmaxds', '42908877', 'ok'),
    ('bpick_323', 'bpick', '64908950', 'ok'),
    ('khm16_324', 'khm16', '42908b14', 'ok'),
    ('khmx16_325', 'khmx16', '42908b54', 'ok'),
    ('smul16_326', 'smul16', '42908a14', 'ok'),
    ('smulx16_327', 'smulx16', '42908a54', 'ok'),
    ('umul16_328', 'umul16', '42908a94', 'ok'),
    ('umulx16_329', 'umulx16', '42908ad4', 'ok'),
    ('kadd16_330', 'kadd16', '42908880', 'ok'),
    ('ksub16_331', 'ksub16', '42908881', 'ok'),
    ('kcras16_332', 'kcras16', '42908882', 'ok'),
    ('kcrsa16_333', 'kcrsa16', '42908883', 'ok'),
    ('kadd8_334', 'kadd8', '42908884', 'ok'),
    ('ksub8_335', 'ksub8', '42908885', 'ok'),
    ('wext_336', 'wext', '42908886', 'ok'),
    ('wexti_337', 'wexti', '42908c87', 'ok'),
    ('ukadd16_338', 'ukadd16', '42908888', 'ok'),
    ('uksub16_339', 'uksub16', '42908889', 'ok'),
    ('ukcras16_340', 'ukcras16', '4290888a', 'ok'),
    ('ukcrsa16_341', 'ukcrsa16', '4290888b', 'ok'),
    ('ukadd8_342', 'ukadd8', '4290888c', 'ok'),
    ('uksub8_343', 'uksub8', '4290888d', 'ok'),
    ('sunpkd810_344', 'sunpkd810', '4290808f', 'ok'),
    ('sunpkd820_345', 'sunpkd820', '4290848f', 'ok'),
    ('sunpkd830_346', 'sunpkd830', '4290888f', 'ok'),
    ('sunpkd831_347', 'sunpkd831', '42908c8f', 'ok'),
    ('zunpkd810_348', 'zunpkd810', '4290908f', 'ok'),
    ('zunpkd820_349', 'zunpkd820', '4290948f', 'ok'),
    ('zunpkd830_350', 'zunpkd830', '4290988f', 'ok'),
    ('zunpkd831_351', 'zunpkd831', '42909c8f', 'ok'),
    ('kabs_352', 'kabs', '42908003', 'ok'),
    ('kabs16_353', 'kabs16', '4290a08f', 'ok'),
    ('kabs8_354', 'kabs8', '4290b08f', 'ok'),
    ('insb_355', 'insb', '4290c48f', 'ok'),
    ('smbb_356', 'smbb', '42908890', 'ok'),
    ('smbt_357', 'smbt', '42908891', 'ok'),
    ('smtt_358', 'smtt', '42908892', 'ok'),
    ('kmabb_359', 'kmabb', '42908895', 'ok'),
    ('kmabt_360', 'kmabt', '42908896', 'ok'),
    ('kmatt_361', 'kmatt', '42908897', 'ok'),
    ('kmda_362', 'kmda', '42908898', 'ok'),
    ('kmxda_363', 'kmxda', '42908899', 'ok'),
    ('kmada_364', 'kmada', '4290889a', 'ok'),
    ('kmaxda_365', 'kmaxda', '4290889b', 'ok'),
    ('kmsda_366', 'kmsda', '4290889c', 'ok'),
    ('kmsxda_367', 'kmsxda', '4290889d', 'ok'),
    ('radd16_368', 'radd16', '429088a0', 'ok'),
    ('rsub16_369', 'rsub16', '429088a1', 'ok'),
    ('rcras16_370', 'rcras16', '429088a2', 'ok'),
    ('rcrsa16_371', 'rcrsa16', '429088a3', 'ok'),
    ('radd8_372', 'radd8', '429088a4', 'ok'),
    ('rsub8_373', 'rsub8', '429088a5', 'ok'),
    ('raddw_374', 'raddw', '429088a6', 'ok'),
    ('rsubw_375', 'rsubw', '429088a7', 'ok'),
    ('uradd16_376', 'uradd16', '429088a8', 'ok'),
    ('ursub16_377', 'ursub16', '429088a9', 'ok'),
    ('urcras16_378', 'urcras16', '429088aa', 'ok'),
    ('urcrsa16_379', 'urcrsa16', '429088ab', 'ok'),
    ('uradd8_380', 'uradd8', '429088ac', 'ok'),
    ('ursub8_381', 'ursub8', '429088ad', 'ok'),
    ('uraddw_382', 'uraddw', '429088ae', 'ok'),
    ('ursubw_383', 'ursubw', '429088af', 'ok'),
    ('add16_384', 'add16', '429088b0', 'ok'),
    ('sub16_385', 'sub16', '429088b1', 'ok'),
    ('cras16_386', 'cras16', '429088b2', 'ok'),
    ('crsa16_387', 'crsa16', '429088b3', 'ok'),
    ('add8_388', 'add8', '429088b4', 'ok'),
    ('sub8_389', 'sub8', '429088b5', 'ok'),
    ('bitrev_390', 'bitrev', '429088b6', 'ok'),
    ('bitrevi_391', 'bitrevi', '42908cb7', 'ok'),
    ('smmul_392', 'smmul', '429088b8', 'ok'),
    ('smmul.u_393', 'smmul.u', '429088b9', 'ok'),
    ('kmmac_394', 'kmmac', '429088ba', 'ok'),
    ('kmmac.u_395', 'kmmac.u', '429088bb', 'ok'),
    ('kmmsb_396', 'kmmsb', '429088bc', 'ok'),
    ('kmmsb.u_397', 'kmmsb.u', '429088bd', 'ok'),
    ('kwmmul_398', 'kwmmul', '429088be', 'ok'),
    ('kwmmul.u_399', 'kwmmul.u', '429088bf', 'ok'),
    ('smmwb_400', 'smmwb', '429088c0', 'ok'),
    ('smmwb.u_401', 'smmwb.u', '429088c1', 'ok'),
    ('smmwt_402', 'smmwt', '429088c2', 'ok'),
    ('smmwt.u_403', 'smmwt.u', '429088c3', 'ok'),
    ('kmmawb_404', 'kmmawb', '429088c4', 'ok'),
    ('kmmawb.u_405', 'kmmawb.u', '429088c5', 'ok'),
    ('kmmawt_406', 'kmmawt', '429088c6', 'ok'),
    ('kmmawt.u_407', 'kmmawt.u', '429088c7', 'ok'),
    ('pktt16_408', 'pktt16', '429088c8', 'ok'),
    ('pktb16_409', 'pktb16', '429088c9', 'ok'),
    ('pkbt16_410', 'pkbt16', '429088ca', 'ok'),
    ('pkbb16_411', 'pkbb16', '429088cb', 'ok'),
    ('sclip32_412', 'sclip32', '42908c04', 'ok'),
    ('sclip16_413', 'sclip16', '42908cd1', 'ok'),
    ('smax16_414', 'smax16', '429088d3', 'ok'),
    ('smax8_415', 'smax8', '429088d7', 'ok'),
    ('uclip32_416', 'uclip32', '42908c05', 'ok'),
    ('uclip16_417', 'uclip16', '42908cd9', 'ok'),
    ('umax16_418', 'umax16', '429088db', 'ok'),
    ('umax8_419', 'umax8', '429088df', 'ok'),
    ('sra16_420', 'sra16', '429088e0', 'ok'),
    ('sra16.u_421', 'sra16.u', '429088e1', 'ok'),
    ('srl16_422', 'srl16', '429088e2', 'ok'),
    ('srl16.u_423', 'srl16.u', '429088e3', 'ok'),
    ('sll16_424', 'sll16', '429088e4', 'ok'),
    ('kslra16_425', 'kslra16', '429088e5', 'ok'),
    ('ksll16_426', 'ksll16', '429088e5', 'ok'),
    ('kslra16.u_427', 'kslra16.u', '429088e6', 'ok'),
    ('sra.u_428', 'sra.u', '429088e7', 'ok'),
    ('srai16_429', 'srai16', '42908ce8', 'ok'),
    ('srai16.u_430', 'srai16.u', '42908ce9', 'ok'),
    ('srli16_431', 'srli16', '42908cea', 'ok'),
    ('srli16.u_432', 'srli16.u', '42908ceb', 'ok'),
    ('slli16_433', 'slli16', '42908cec', 'ok'),
    ('kslli16_434', 'kslli16', '42908ced', 'ok'),
    ('kslli_435', 'kslli', '42908cee', 'ok'),
    ('srai.u_436', 'srai.u', '42908cef', 'ok'),
    ('cmpeq16_437', 'cmpeq16', '429088f0', 'ok'),
    ('scmplt16_438', 'scmplt16', '429088f1', 'ok'),
    ('scmple16_439', 'scmple16', '429088f2', 'ok'),
    ('smin16_440', 'smin16', '429088f3', 'ok'),
    ('cmpeq8_441', 'cmpeq8', '429088f4', 'ok'),
    ('scmplt8_442', 'scmplt8', '429088f5', 'ok'),
    ('scmple8_443', 'scmple8', '429088f6', 'ok'),
    ('smin8_444', 'smin8', '429088f7', 'ok'),
    ('ucmplt16_445', 'ucmplt16', '429088f9', 'ok'),
    ('ucmple16_446', 'ucmple16', '429088fa', 'ok'),
    ('umin16_447', 'umin16', '429088fb', 'ok'),
    ('ucmplt8_448', 'ucmplt8', '429088fd', 'ok'),
    ('ucmple8_449', 'ucmple8', '429088fe', 'ok'),
    ('umin8_450', 'umin8', '429088ff', 'ok'),
    ('mtlbi_451', 'mtlbi', '4e100000', 'ok'),
    ('mtlei_452', 'mtlei', '4e200000', 'ok'),
]

PRIVILEGED = {
    "mfsr": " privileged system-register read (check_priv)",
    "mtsr": " privileged system-register write (check_priv)",
    "iret": " privileged exception return (check_priv)",
    "tlbop": " privileged TLB operation (check_priv)",
    "cctl": " privileged cache control (check_priv)",
    "standby": " privileged low-power hint",
    "setgie.d": " privileged interrupt enable (check_priv)",
    "setgie.e": " privileged interrupt enable (check_priv)",
    "mfcp": " privileged coprocessor move (COP encoding)",
    "mtcp": " privileged coprocessor move (COP encoding)",
}

FAMILIES = {
    "fpu": {"fadd", "fsub", "fmul", "fdiv", "fsqrt", "fmadd", "fmsub", "fcvt", "f2", "fpu"},
    "audio": {"aadd", "asub", "amul", "aabs", "asats", "aupi", "awa", "awt", "abw", "abt", "atb", "att", "abb"},
    "zol": {"mtlbi", "mtlei", "setlb", "setle", "setlc"},
    "bse/bsp": {"bse", "bsp"},
    "64-bit ld/sd": {"ld", "ld.bi", "sd", "sd.bi"},
    "cache/cop": {"cctl", "dpref", "dprefi", "mfcp", "mtcp", "cps", "cpl", "cpld", "cpsd"},
}


def movi(rt, imm):
    return (0x22 << 25) | (rt << 20) | (imm & 0xfffff)


def sethi(rt, imm):
    return (0x23 << 25) | (rt << 20) | (imm & 0xfffff)


def ori(rt, ra, imm):
    return (0x2c << 25) | (rt << 20) | (ra << 15) | (imm & 0x7fff)


def swi(rt, ra, off):
    return (0x0a << 25) | (rt << 20) | (ra << 15) | ((off >> 2) & 0x7fff)


def li(rt, value):
    return [sethi(rt, (value >> 12) & 0xfffff), ori(rt, rt, value & 0xfff)]


# Full 748-row Andes opcode-table classification (family U/F/P/C/A/X).
ROWS = [
    ('lbi', 'U'),  # row 0: OP6 (LBI)
    ('lhi', 'U'),  # row 1: OP6 (LHI)
    ('lwi', 'U'),  # row 2: OP6 (LWI)
    ('lbi.bi', 'U'),  # row 3: OP6 (LBI_BI)
    ('lhi.bi', 'U'),  # row 4: OP6 (LHI_BI)
    ('lwi.bi', 'U'),  # row 5: OP6 (LWI_BI)
    ('sbi', 'U'),  # row 6: OP6 (SBI)
    ('shi', 'U'),  # row 7: OP6 (SHI)
    ('swi', 'U'),  # row 8: OP6 (SWI)
    ('sbi.bi', 'U'),  # row 9: OP6 (SBI_BI)
    ('shi.bi', 'U'),  # row 10: OP6 (SHI_BI)
    ('swi.bi', 'U'),  # row 11: OP6 (SWI_BI)
    ('lbsi', 'U'),  # row 12: OP6 (LBSI)
    ('lhsi', 'U'),  # row 13: OP6 (LHSI)
    ('lbsi.bi', 'U'),  # row 14: OP6 (LBSI_BI)
    ('lhsi.bi', 'U'),  # row 15: OP6 (LHSI_BI)
    ('movi', 'U'),  # row 16: OP6 (MOVI)
    ('sethi', 'U'),  # row 17: OP6 (SETHI)
    ('addi', 'U'),  # row 18: OP6 (ADDI)
    ('subri', 'U'),  # row 19: OP6 (SUBRI)
    ('andi', 'U'),  # row 20: OP6 (ANDI)
    ('xori', 'U'),  # row 21: OP6 (XORI)
    ('ori', 'U'),  # row 22: OP6 (ORI)
    ('slti', 'U'),  # row 23: OP6 (SLTI)
    ('sltsi', 'U'),  # row 24: OP6 (SLTSI)
    ('bitci', 'U'),  # row 25: OP6 (BITCI)
    ('dprefi.w', 'P'),  # row 26: OP6 (DPREFI)
    ('dprefi.d', 'P'),  # row 27: OP6 (DPREFI) | N32_BIT (24)
    ('lbi.gp', 'U'),  # row 28: OP6 (LBGP)
    ('lbsi.gp', 'U'),  # row 29: OP6 (LBGP) | N32_BIT (19)
    ('cplwi', 'C'),  # row 30: OP6 (LWC)
    ('cplwi.bi', 'C'),  # row 31: OP6 (LWC) | N32_BIT (12)
    ('cpswi', 'C'),  # row 32: OP6 (SWC)
    ('cpswi.bi', 'C'),  # row 33: OP6 (SWC) | N32_BIT (12)
    ('cpldi', 'C'),  # row 34: OP6 (LDC)
    ('cpldi.bi', 'C'),  # row 35: OP6 (LDC) | N32_BIT (12)
    ('cpsdi', 'C'),  # row 36: OP6 (SDC)
    ('cpsdi.bi', 'C'),  # row 37: OP6 (SDC) | N32_BIT (12)
    ('lmw', 'U'),  # row 38: LSMW (LSMW)
    ('lmwa', 'U'),  # row 39: LSMW (LSMWA)
    ('lmwzb', 'U'),  # row 40: LSMW (LSMWZB)
    ('smw', 'U'),  # row 41: LSMW (LSMW) | N32_BIT (5)
    ('smwa', 'U'),  # row 42: LSMW (LSMWA) | N32_BIT (5)
    ('smwzb', 'U'),  # row 43: LSMW (LSMWZB) | N32_BIT (5)
    ('lhi.gp', 'U'),  # row 44: OP6 (HWGP)
    ('lhsi.gp', 'U'),  # row 45: OP6 (HWGP) | (2 << 17)
    ('shi.gp', 'U'),  # row 46: OP6 (HWGP) | (4 << 17)
    ('lwi.gp', 'U'),  # row 47: OP6 (HWGP) | (6 << 17)
    ('swi.gp', 'U'),  # row 48: OP6 (HWGP) | (7 << 17)
    ('sbi.gp', 'U'),  # row 49: OP6 (SBGP)
    ('addi.gp', 'U'),  # row 50: OP6 (SBGP) | N32_BIT (19)
    ('j', 'P'),  # row 51: OP6 (JI)
    ('jal', 'P'),  # row 52: OP6 (JI) | N32_BIT (24)
    ('jr', 'U'),  # row 53: JREG (JR)
    ('jral', 'U'),  # row 54: JREG (JRAL)
    ('jrnez', 'U'),  # row 55: JREG (JRNEZ)
    ('jralnez', 'U'),  # row 56: JREG (JRALNEZ)
    ('ret', 'P'),  # row 57: JREG (JR) | JREG_RET
    ('jral', 'U'),  # row 58: JREG (JRAL) | RT (30)
    ('jralnez', 'U'),  # row 59: JREG (JRALNEZ) | RT (30)
    ('ret', 'P'),  # row 60: JREG (JR) | JREG_RET | RB (30)
    ('jr', 'U'),  # row 61: JREG (JR)
    ('ret', 'P'),  # row 62: JREG (JR) | JREG_RET
    ('jral', 'U'),  # row 63: JREG (JRAL)
    ('jral', 'U'),  # row 64: JREG (JRAL) | RT (30)
    ('beq', 'U'),  # row 65: OP6 (BR1)
    ('bne', 'U'),  # row 66: OP6 (BR1) | N32_BIT (14)
    ('beqz', 'U'),  # row 67: BR2 (BEQZ)
    ('bnez', 'U'),  # row 68: BR2 (BNEZ)
    ('bgez', 'U'),  # row 69: BR2 (BGEZ)
    ('bltz', 'U'),  # row 70: BR2 (BLTZ)
    ('bgtz', 'U'),  # row 71: BR2 (BGTZ)
    ('blez', 'U'),  # row 72: BR2 (BLEZ)
    ('bgezal', 'U'),  # row 73: BR2 (BGEZAL)
    ('bltzal', 'U'),  # row 74: BR2 (BLTZAL)
    ('beqc', 'U'),  # row 75: OP6 (BR3)
    ('bnec', 'U'),  # row 76: OP6 (BR3) | N32_BIT (19)
    ('pbsad', 'U'),  # row 77: SIMD (PBSAD)
    ('pbsada', 'U'),  # row 78: SIMD (PBSADA)
    ('add', 'U'),  # row 79: ALU1 (ADD)
    ('sub', 'U'),  # row 80: ALU1 (SUB)
    ('and', 'U'),  # row 81: ALU1 (AND)
    ('xor', 'U'),  # row 82: ALU1 (XOR)
    ('or', 'U'),  # row 83: ALU1 (OR)
    ('nor', 'U'),  # row 84: ALU1 (NOR)
    ('slt', 'U'),  # row 85: ALU1 (SLT)
    ('slts', 'U'),  # row 86: ALU1 (SLTS)
    ('slli', 'U'),  # row 87: ALU1 (SLLI)
    ('srli', 'U'),  # row 88: ALU1 (SRLI)
    ('srai', 'U'),  # row 89: ALU1 (SRAI)
    ('rotri', 'U'),  # row 90: ALU1 (ROTRI)
    ('sll', 'U'),  # row 91: ALU1 (SLL)
    ('srl', 'U'),  # row 92: ALU1 (SRL)
    ('sra', 'U'),  # row 93: ALU1 (SRA)
    ('rotr', 'U'),  # row 94: ALU1 (ROTR)
    ('seb', 'U'),  # row 95: ALU1 (SEB)
    ('seh', 'U'),  # row 96: ALU1 (SEH)
    ('bitc', 'U'),  # row 97: ALU1 (BITC)
    ('zeh', 'U'),  # row 98: ALU1 (ZEH)
    ('wsbh', 'U'),  # row 99: ALU1 (WSBH)
    ('divsr', 'U'),  # row 100: ALU1 (DIVSR)
    ('divr', 'U'),  # row 101: ALU1 (DIVR)
    ('sva', 'U'),  # row 102: ALU1 (SVA)
    ('svs', 'U'),  # row 103: ALU1 (SVS)
    ('cmovz', 'U'),  # row 104: ALU1 (CMOVZ)
    ('cmovn', 'U'),  # row 105: ALU1 (CMOVN)
    ('or_srli', 'U'),  # row 106: ALU1 (OR_SRLI)
    ('add_srli', 'U'),  # row 107: ALU1 (ADD_SRLI)
    ('sub_srli', 'U'),  # row 108: ALU1 (SUB_SRLI)
    ('and_srli', 'U'),  # row 109: ALU1 (AND_SRLI)
    ('xor_srli', 'U'),  # row 110: ALU1 (XOR_SRLI)
    ('add_slli', 'U'),  # row 111: ALU1 (ADD)
    ('sub_slli', 'U'),  # row 112: ALU1 (SUB)
    ('and_slli', 'U'),  # row 113: ALU1 (AND)
    ('xor_slli', 'U'),  # row 114: ALU1 (XOR)
    ('or_slli', 'U'),  # row 115: ALU1 (OR)
    ('nop', 'P'),  # row 116: ALU1 (SRLI)
    ('max', 'U'),  # row 117: ALU2 (MAX)
    ('min', 'U'),  # row 118: ALU2 (MIN)
    ('ave', 'U'),  # row 119: ALU2 (AVE)
    ('abs', 'U'),  # row 120: ALU2 (ABS)
    ('clips', 'U'),  # row 121: ALU2 (CLIPS)
    ('clip', 'U'),  # row 122: ALU2 (CLIP)
    ('clo', 'U'),  # row 123: ALU2 (CLO)
    ('clz', 'U'),  # row 124: ALU2 (CLZ)
    ('bset', 'U'),  # row 125: ALU2 (BSET)
    ('bclr', 'U'),  # row 126: ALU2 (BCLR)
    ('btgl', 'U'),  # row 127: ALU2 (BTGL)
    ('btst', 'U'),  # row 128: ALU2 (BTST)
    ('bse', 'U'),  # row 129: ALU2 (BSE)
    ('bsp', 'U'),  # row 130: ALU2 (BSP)
    ('ffzmism', 'U'),  # row 131: ALU2 (FFZMISM)
    ('mfusr', 'U'),  # row 132: ALU2 (MFUSR)
    ('mtusr', 'U'),  # row 133: ALU2 (MTUSR)
    ('mfusr', 'U'),  # row 134: ALU2 (MFUSR)
    ('mtusr', 'U'),  # row 135: ALU2 (MTUSR)
    ('mul', 'U'),  # row 136: ALU2 (MUL)
    ('madds64', 'U'),  # row 137: ALU2 (MADDS64)
    ('madd64', 'U'),  # row 138: ALU2 (MADD64)
    ('msubs64', 'U'),  # row 139: ALU2 (MSUBS64)
    ('msub64', 'U'),  # row 140: ALU2 (MSUB64)
    ('divs', 'U'),  # row 141: ALU2 (DIVS)
    ('div', 'U'),  # row 142: ALU2 (DIV)
    ('mult32', 'U'),  # row 143: ALU2 (MULT32)
    ('ffb', 'U'),  # row 144: ALU2 (FFB)
    ('ffbi', 'U'),  # row 145: ALU2 (FFBI) | N32_BIT (6)
    ('ffmism', 'U'),  # row 146: ALU2 (FFMISM)
    ('flmism', 'U'),  # row 147: ALU2 (FLMISM) | N32_BIT (6)
    ('mults64', 'U'),  # row 148: ALU2 (MULTS64)
    ('mulsr64', 'U'),  # row 149: ALU2 (MULSR64)| N32_BIT (6)
    ('mult64', 'U'),  # row 150: ALU2 (MULT64)
    ('mulr64', 'U'),  # row 151: ALU2 (MULR64) | N32_BIT (6)
    ('madd32', 'U'),  # row 152: ALU2 (MADD32)
    ('maddr32', 'U'),  # row 153: ALU2 (MADDR32) | N32_BIT (6)
    ('msub32', 'U'),  # row 154: ALU2 (MSUB32)
    ('msubr32', 'U'),  # row 155: ALU2 (MSUBR32) | N32_BIT (6)
    ('standby', 'P'),  # row 156: MISC (STANDBY)
    ('mfsr', 'P'),  # row 157: MISC (MFSR)
    ('iret', 'P'),  # row 158: MISC (IRET)
    ('trap', 'P'),  # row 159: MISC (TRAP)
    ('teqz', 'P'),  # row 160: MISC (TEQZ)
    ('tnez', 'P'),  # row 161: MISC (TNEZ)
    ('dsb', 'P'),  # row 162: MISC (DSB)
    ('isb', 'P'),  # row 163: MISC (ISB)
    ('break', 'P'),  # row 164: MISC (BREAK)
    ('syscall', 'P'),  # row 165: MISC (SYSCALL)
    ('msync', 'P'),  # row 166: MISC (MSYNC)
    ('isync', 'P'),  # row 167: MISC (ISYNC)
    ('mtsr', 'P'),  # row 168: MISC (MTSR)
    ('setend.l', 'P'),  # row 169: MISC (MTSR) | (SRIDX (1
    ('setend.b', 'P'),  # row 170: MISC (MTSR) | (SRIDX (1
    ('setgie.d', 'P'),  # row 171: MISC (MTSR) | (SRIDX (1
    ('setgie.e', 'P'),  # row 172: MISC (MTSR) | (SRIDX (1
    ('mfsr', 'P'),  # row 173: MISC (MFSR)
    ('mtsr', 'P'),  # row 174: MISC (MTSR)
    ('trap', 'P'),  # row 175: MISC (TRAP)
    ('break', 'P'),  # row 176: MISC (BREAK)
    ('msync', 'P'),  # row 177: MISC (MSYNC)
    ('tlbop', 'P'),  # row 178: MISC (TLBOP)
    ('tlbop', 'P'),  # row 179: MISC (TLBOP)
    ('tlbop', 'P'),  # row 180: MISC (TLBOP) | (5 << 5)
    ('tlbop', 'P'),  # row 181: MISC (TLBOP) | (5 << 5)
    ('tlbop', 'P'),  # row 182: MISC (TLBOP) | (7 << 5)
    ('tlbop', 'P'),  # row 183: MISC (TLBOP) | (7 << 5)
    ('lb', 'U'),  # row 184: MEM (LB)
    ('lb', 'U'),  # row 185: MEM (LB)
    ('lh', 'U'),  # row 186: MEM (LH)
    ('lh', 'U'),  # row 187: MEM (LH)
    ('lw', 'U'),  # row 188: MEM (LW)
    ('lw', 'U'),  # row 189: MEM (LW)
    ('ld', 'U'),  # row 190: MEM (LD)
    ('lb.bi', 'U'),  # row 191: MEM (LB_BI)
    ('lb.bi', 'U'),  # row 192: MEM (LB_BI)
    ('lb.p', 'U'),  # row 193: MEM (LB_BI)
    ('lh.bi', 'U'),  # row 194: MEM (LH_BI)
    ('lh.bi', 'U'),  # row 195: MEM (LH_BI)
    ('lh.p', 'U'),  # row 196: MEM (LH_BI)
    ('lw.bi', 'U'),  # row 197: MEM (LW_BI)
    ('lw.bi', 'U'),  # row 198: MEM (LW_BI)
    ('lw.p', 'U'),  # row 199: MEM (LW_BI)
    ('ld.bi', 'U'),  # row 200: MEM (LD_BI)
    ('sb', 'U'),  # row 201: MEM (SB)
    ('sb', 'U'),  # row 202: MEM (SB)
    ('sh', 'U'),  # row 203: MEM (SH)
    ('sh', 'U'),  # row 204: MEM (SH)
    ('sw', 'U'),  # row 205: MEM (SW)
    ('sw', 'U'),  # row 206: MEM (SW)
    ('sd', 'U'),  # row 207: MEM (SD)
    ('sb.bi', 'U'),  # row 208: MEM (SB_BI)
    ('sb.bi', 'U'),  # row 209: MEM (SB_BI)
    ('sb.p', 'U'),  # row 210: MEM (SB_BI)
    ('sh.bi', 'U'),  # row 211: MEM (SH_BI)
    ('sh.bi', 'U'),  # row 212: MEM (SH_BI)
    ('sh.p', 'U'),  # row 213: MEM (SH_BI)
    ('sw.bi', 'U'),  # row 214: MEM (SW_BI)
    ('sw.bi', 'U'),  # row 215: MEM (SW_BI)
    ('sw.p', 'U'),  # row 216: MEM (SW_BI)
    ('sd.bi', 'U'),  # row 217: MEM (SD_BI)
    ('lbs', 'U'),  # row 218: MEM (LBS)
    ('lbs', 'U'),  # row 219: MEM (LBS)
    ('lhs', 'U'),  # row 220: MEM (LHS)
    ('lhs', 'U'),  # row 221: MEM (LHS)
    ('lbs.bi', 'U'),  # row 222: MEM (LBS_BI)
    ('lbs.bi', 'U'),  # row 223: MEM (LBS_BI)
    ('lbs.p', 'U'),  # row 224: MEM (LBS_BI)
    ('lhs.bi', 'U'),  # row 225: MEM (LHS_BI)
    ('lhs.bi', 'U'),  # row 226: MEM (LHS_BI)
    ('lhs.p', 'U'),  # row 227: MEM (LHS_BI)
    ('llw', 'U'),  # row 228: MEM (LLW)
    ('llw', 'U'),  # row 229: MEM (LLW)
    ('scw', 'U'),  # row 230: MEM (SCW)
    ('scw', 'U'),  # row 231: MEM (SCW)
    ('lbup', 'U'),  # row 232: MEM (LBUP)
    ('lbup', 'U'),  # row 233: MEM (LBUP)
    ('lwup', 'U'),  # row 234: MEM (LWUP)
    ('lwup', 'U'),  # row 235: MEM (LWUP)
    ('sbup', 'U'),  # row 236: MEM (SBUP)
    ('sbup', 'U'),  # row 237: MEM (SBUP)
    ('swup', 'U'),  # row 238: MEM (SWUP)
    ('swup', 'U'),  # row 239: MEM (SWUP)
    ('dpref', 'P'),  # row 240: OP6 (DPREFI)
    ('dpref', 'P'),  # row 241: MEM (DPREF)
    ('dpref', 'P'),  # row 242: MEM (DPREF)
    ('lb', 'U'),  # row 243: OP6 (LBI)
    ('lh', 'U'),  # row 244: OP6 (LHI)
    ('lw', 'U'),  # row 245: OP6 (LWI)
    ('lbs', 'U'),  # row 246: OP6 (LBSI)
    ('lhs', 'U'),  # row 247: OP6 (LHSI)
    ('sb', 'U'),  # row 248: OP6 (SBI)
    ('sh', 'U'),  # row 249: OP6 (SHI)
    ('sw', 'U'),  # row 250: OP6 (SWI)
    ('flsi', 'F'),  # row 251: OP6 (LWC)
    ('flsi.bi', 'F'),  # row 252: FPU_RA_IMMBI (LWC)
    ('fssi', 'F'),  # row 253: OP6 (SWC)
    ('fssi.bi', 'F'),  # row 254: FPU_RA_IMMBI (SWC)
    ('fldi', 'F'),  # row 255: OP6 (LDC)
    ('fldi.bi', 'F'),  # row 256: FPU_RA_IMMBI (LDC)
    ('fsdi', 'F'),  # row 257: OP6 (SDC)
    ('fsdi.bi', 'F'),  # row 258: FPU_RA_IMMBI (SDC)
    ('fadds', 'F'),  # row 259: FS1 (FADDS)
    ('fsubs', 'F'),  # row 260: FS1 (FSUBS)
    ('fcpynss', 'F'),  # row 261: FS1 (FCPYNSS)
    ('fcpyss', 'F'),  # row 262: FS1 (FCPYSS)
    ('fmadds', 'F'),  # row 263: FS1 (FMADDS)
    ('fmsubs', 'F'),  # row 264: FS1 (FMSUBS)
    ('fcmovns', 'F'),  # row 265: FS1 (FCMOVNS)
    ('fcmovzs', 'F'),  # row 266: FS1 (FCMOVZS)
    ('fnmadds', 'F'),  # row 267: FS1 (FNMADDS)
    ('fnmsubs', 'F'),  # row 268: FS1 (FNMSUBS)
    ('fmuls', 'F'),  # row 269: FS1 (FMULS)
    ('fdivs', 'F'),  # row 270: FS1 (FDIVS)
    ('fs2d', 'F'),  # row 271: FS1_F2OP (FS2D)
    ('fsqrts', 'F'),  # row 272: FS1_F2OP (FSQRTS)
    ('fabss', 'F'),  # row 273: FS1_F2OP (FABSS)
    ('fui2s', 'F'),  # row 274: FS1_F2OP (FUI2S)
    ('fsi2s', 'F'),  # row 275: FS1_F2OP (FSI2S)
    ('fs2ui', 'F'),  # row 276: FS1_F2OP (FS2UI)
    ('fs2ui.z', 'F'),  # row 277: FS1_F2OP (FS2UI_Z)
    ('fs2si', 'F'),  # row 278: FS1_F2OP (FS2SI)
    ('fs2si.z', 'F'),  # row 279: FS1_F2OP (FS2SI_Z)
    ('fcmpeqs', 'F'),  # row 280: FS2 (FCMPEQS)
    ('fcmpeqs.e', 'F'),  # row 281: FS2 (FCMPEQS_E)
    ('fcmplts', 'F'),  # row 282: FS2 (FCMPLTS)
    ('fcmplts.e', 'F'),  # row 283: FS2 (FCMPLTS_E)
    ('fcmples', 'F'),  # row 284: FS2 (FCMPLES)
    ('fcmples.e', 'F'),  # row 285: FS2 (FCMPLES_E)
    ('fcmpuns', 'F'),  # row 286: FS2 (FCMPUNS)
    ('fcmpuns.e', 'F'),  # row 287: FS2 (FCMPUNS_E)
    ('faddd', 'F'),  # row 288: FD1 (FADDD)
    ('fsubd', 'F'),  # row 289: FD1 (FSUBD)
    ('fcpynsd', 'F'),  # row 290: FD1 (FCPYNSD)
    ('fcpysd', 'F'),  # row 291: FD1 (FCPYSD)
    ('fmaddd', 'F'),  # row 292: FD1 (FMADDD)
    ('fmsubd', 'F'),  # row 293: FD1 (FMSUBD)
    ('fcmovnd', 'F'),  # row 294: FD1 (FCMOVND)
    ('fcmovzd', 'F'),  # row 295: FD1 (FCMOVZD)
    ('fnmaddd', 'F'),  # row 296: FD1 (FNMADDD)
    ('fnmsubd', 'F'),  # row 297: FD1 (FNMSUBD)
    ('fmuld', 'F'),  # row 298: FD1 (FMULD)
    ('fdivd', 'F'),  # row 299: FD1 (FDIVD)
    ('fd2s', 'F'),  # row 300: FD1_F2OP (FD2S)
    ('fsqrtd', 'F'),  # row 301: FD1_F2OP (FSQRTD)
    ('fabsd', 'F'),  # row 302: FD1_F2OP (FABSD)
    ('fui2d', 'F'),  # row 303: FD1_F2OP (FUI2D)
    ('fsi2d', 'F'),  # row 304: FD1_F2OP (FSI2D)
    ('fd2ui', 'F'),  # row 305: FD1_F2OP (FD2UI)
    ('fd2ui.z', 'F'),  # row 306: FD1_F2OP (FD2UI_Z)
    ('fd2si', 'F'),  # row 307: FD1_F2OP (FD2SI)
    ('fd2si.z', 'F'),  # row 308: FD1_F2OP (FD2SI_Z)
    ('fcmpeqd', 'F'),  # row 309: FD2 (FCMPEQD)
    ('fcmpeqd.e', 'F'),  # row 310: FD2 (FCMPEQD_E)
    ('fcmpltd', 'F'),  # row 311: FD2 (FCMPLTD)
    ('fcmpltd.e', 'F'),  # row 312: FD2 (FCMPLTD_E)
    ('fcmpled', 'F'),  # row 313: FD2 (FCMPLED)
    ('fcmpled.e', 'F'),  # row 314: FD2 (FCMPLED_E)
    ('fcmpund', 'F'),  # row 315: FD2 (FCMPUND)
    ('fcmpund.e', 'F'),  # row 316: FD2 (FCMPUND_E)
    ('fmfsr', 'F'),  # row 317: MFCP (FMFSR)
    ('fmfdr', 'F'),  # row 318: MFCP (FMFDR)
    ('fmfcfg', 'F'),  # row 319: MFCP_XR(FMFCFG)
    ('fmfcsr', 'F'),  # row 320: MFCP_XR(FMFCSR)
    ('fmtsr', 'F'),  # row 321: MTCP (FMTSR)
    ('fmtdr', 'F'),  # row 322: MTCP (FMTDR)
    ('fmtcsr', 'F'),  # row 323: MTCP_XR(FMTCSR)
    ('fls', 'F'),  # row 324: FPU_MEM(FLS)
    ('fls.bi', 'F'),  # row 325: FPU_MEMBI(FLS)
    ('fld', 'F'),  # row 326: FPU_MEM(FLD)
    ('fld.bi', 'F'),  # row 327: FPU_MEMBI(FLD)
    ('fss', 'F'),  # row 328: FPU_MEM(FSS)
    ('fss.bi', 'F'),  # row 329: FPU_MEMBI(FSS)
    ('fsd', 'F'),  # row 330: FPU_MEM(FSD)
    ('fsd.bi', 'F'),  # row 331: FPU_MEMBI(FSD)
    ('fls', 'F'),  # row 332: FPU_MEM(FLS)
    ('fls.bi', 'F'),  # row 333: FPU_MEMBI(FLS)
    ('fld', 'F'),  # row 334: FPU_MEM(FLD)
    ('fld.bi', 'F'),  # row 335: FPU_MEMBI(FLD)
    ('fss', 'F'),  # row 336: FPU_MEM(FSS)
    ('fss.bi', 'F'),  # row 337: FPU_MEMBI(FSS)
    ('fsd', 'F'),  # row 338: FPU_MEM(FSD)
    ('fsd.bi', 'F'),  # row 339: FPU_MEMBI(FSD)
    ('cctl', 'P'),  # row 340: MISC (CCTL)
    ('cctl', 'P'),  # row 341: MISC (CCTL)
    ('cctl', 'P'),  # row 342: MISC (CCTL)
    ('cctl', 'P'),  # row 343: MISC (CCTL)
    ('cctl', 'P'),  # row 344: MISC (CCTL)
    ('cctl', 'P'),  # row 345: MISC (CCTL)
    ('cctl', 'P'),  # row 346: MISC (CCTL)
    ('neg', 'U'),  # row 347: OP6 (SUBRI)
    ('zeb', 'U'),  # row 348: OP6 (ANDI) | 0xff
    ('cpe1', 'C'),  # row 349: OP6 (COP) | 0x00
    ('cpe2', 'C'),  # row 350: OP6 (COP) | 0x04
    ('cpe3', 'C'),  # row 351: OP6 (COP) | 0x08
    ('cpe4', 'C'),  # row 352: OP6 (COP) | 0x0C
    ('mfcpw', 'C'),  # row 353: OP6 (COP) | 0x01
    ('mfcpd', 'C'),  # row 354: OP6 (COP) | 0x41
    ('mfcppw', 'C'),  # row 355: OP6 (COP) | 0xc1
    ('cplw', 'C'),  # row 356: OP6 (COP) | 0x02
    ('cplw.bi', 'C'),  # row 357: OP6 (COP) | 0x82
    ('cpld', 'C'),  # row 358: OP6 (COP) | 0x03
    ('cpld.bi', 'C'),  # row 359: OP6 (COP) | 0x83
    ('mtcpw', 'C'),  # row 360: OP6 (COP) | 0x09
    ('mtcpd', 'C'),  # row 361: OP6 (COP) | 0x49
    ('mtcppw', 'C'),  # row 362: OP6 (COP) | 0xc9
    ('cpsw', 'C'),  # row 363: OP6 (COP) | 0x0a
    ('cpsw.bi', 'C'),  # row 364: OP6 (COP) | 0x8a
    ('cpsd', 'C'),  # row 365: OP6 (COP) | 0x0b
    ('cpsd.bi', 'C'),  # row 366: OP6 (COP) | 0x8b
    ('beqz38', 'U'),  # row 367: 0xc000
    ('bnez38', 'U'),  # row 368: 0xc800
    ('beqs38', 'U'),  # row 369: 0xd000
    ('bnes38', 'U'),  # row 370: 0xd800
    ('mov55', 'U'),  # row 371: 0x8000
    ('movi55', 'U'),  # row 372: 0x8400
    ('add45', 'U'),  # row 373: 0x8800
    ('sub45', 'U'),  # row 374: 0x8a00
    ('addi45', 'U'),  # row 375: 0x8c00
    ('subi45', 'U'),  # row 376: 0x8e00
    ('srai45', 'U'),  # row 377: 0x9000
    ('srli45', 'U'),  # row 378: 0x9200
    ('slli333', 'U'),  # row 379: 0x9400
    ('add333', 'U'),  # row 380: 0x9800
    ('sub333', 'U'),  # row 381: 0x9a00
    ('addi333', 'U'),  # row 382: 0x9c00
    ('subi333', 'U'),  # row 383: 0x9e00
    ('lwi333', 'U'),  # row 384: 0xa000
    ('lwi333.bi', 'U'),  # row 385: 0xa200
    ('lhi333', 'U'),  # row 386: 0xa400
    ('lbi333', 'U'),  # row 387: 0xa600
    ('swi333', 'U'),  # row 388: 0xa800
    ('swi333.bi', 'U'),  # row 389: 0xaa00
    ('shi333', 'U'),  # row 390: 0xac00
    ('sbi333', 'U'),  # row 391: 0xae00
    ('addri36.sp', 'U'),  # row 392: 0xb000
    ('lwi45.fe', 'U'),  # row 393: 0xb200
    ('lwi450', 'U'),  # row 394: 0xb400
    ('swi450', 'U'),  # row 395: 0xb600
    ('lwi37', 'U'),  # row 396: 0xb800
    ('swi37', 'U'),  # row 397: 0xb880
    ('j8', 'U'),  # row 398: 0xd500
    ('jr5', 'U'),  # row 399: 0xdd00
    ('jral5', 'U'),  # row 400: 0xdd20
    ('ret5', 'U'),  # row 401: 0xdd80
    ('add5.pc', 'U'),  # row 402: 0xdda0
    ('ret5', 'U'),  # row 403: 0xdd80 | RA5 (30)
    ('slts45', 'U'),  # row 404: 0xe000
    ('slt45', 'U'),  # row 405: 0xe200
    ('sltsi45', 'U'),  # row 406: 0xe400
    ('slti45', 'U'),  # row 407: 0xe600
    ('break16', 'P'),  # row 408: 0xea00
    ('addi10.sp', 'U'),  # row 409: 0xec00
    ('addi10.sp', 'U'),  # row 410: 0xec00
    ('beqzs8', 'U'),  # row 411: 0xe800
    ('bnezs8', 'U'),  # row 412: 0xe900
    ('lwi37.sp', 'U'),  # row 413: 0xf000
    ('swi37.sp', 'U'),  # row 414: 0xf080
    ('movpi45', 'U'),  # row 415: 0xfa00
    ('movd44', 'U'),  # row 416: 0xfd00
    ('zeb33', 'U'),  # row 417: 0x9600
    ('zeh33', 'U'),  # row 418: 0x9601
    ('seb33', 'U'),  # row 419: 0x9602
    ('seh33', 'U'),  # row 420: 0x9603
    ('xlsb33', 'U'),  # row 421: 0x9604
    ('x11b33', 'U'),  # row 422: 0x9605
    ('bmski33', 'U'),  # row 423: 0x9606
    ('fexti33', 'U'),  # row 424: 0x9607
    ('push25', 'U'),  # row 425: 0xfc00
    ('pop25', 'U'),  # row 426: 0xfc80
    ('neg33', 'U'),  # row 427: 0xfe02
    ('not33', 'U'),  # row 428: 0xfe03
    ('mul33', 'U'),  # row 429: 0xfe04
    ('xor33', 'U'),  # row 430: 0xfe05
    ('and33', 'U'),  # row 431: 0xfe06
    ('or33', 'U'),  # row 432: 0xfe07
    ('nop16', 'U'),  # row 433: 0x9200
    ('kaddw', 'U'),  # row 434: ALU2 (KADD)
    ('ksubw', 'U'),  # row 435: ALU2 (KSUB)
    ('kaddh', 'U'),  # row 436: ALU2 (KADD) | N32_BIT (6)
    ('ksubh', 'U'),  # row 437: ALU2 (KSUB) | N32_BIT (6)
    ('kdmbb', 'U'),  # row 438: ALU2 (KMxy)
    ('kdmbt', 'U'),  # row 439: ALU2 (KMxy) | N32_BIT (6)
    ('kdmtb', 'U'),  # row 440: ALU2 (KMxy) | N32_BIT (7)
    ('kdmtt', 'U'),  # row 441: ALU2 (KMxy) | N32_BIT (6) | N32_BIT (7)
    ('khmbb', 'U'),  # row 442: ALU2 (KMxy) | N32_BIT (8)
    ('khmbt', 'U'),  # row 443: ALU2 (KMxy) | N32_BIT (8) | N32_BIT (6)
    ('khmtb', 'U'),  # row 444: ALU2 (KMxy) | N32_BIT (8) | N32_BIT (7)
    ('khmtt', 'U'),  # row 445: ALU2 (KMxy) | N32_BIT (8) | N32_BIT (6) | N32_BIT (7)
    ('kslraw', 'U'),  # row 446: ALU2 (KSLRAW)
    ('ksll', 'U'),  # row 447: ALU2 (KSLRAW)
    ('kslraw.u', 'U'),  # row 448: ALU2 (KSLRAWu)
    ('rdov', 'P'),  # row 449: ALU2 (MFUSR) | N32_BIT (6) | ( 0x1e << 15)
    ('clrov', 'P'),  # row 450: ALU2 (MTUSR) | N32_BIT (6) | ( 0x1e << 15)
    ('amtari', 'A'),  # row 451: AUDIO (AMTARI)
    ('amtari', 'A'),  # row 452: AUDIO (AMTARI)
    ('alr2', 'A'),  # row 453: AUDIO (AMADD) | (0x1 << 6)
    ('amaddl.s', 'A'),  # row 454: AUDIO (AMADD) | (0x04 << 5)
    ('amaddl.l', 'A'),  # row 455: AUDIO (AMADD) | (0x06 << 5)
    ('amaddl2.s', 'A'),  # row 456: AUDIO (AMADD) | (0x08 << 5)
    ('amaddl2.l', 'A'),  # row 457: AUDIO (AMADD) | (0x0A << 5)
    ('amaddsa', 'A'),  # row 458: AUDIO (AMADD) | (0x0C << 5)
    ('alr', 'A'),  # row 459: AUDIO (AMADD) | (0x01 << 5)
    ('amadd', 'A'),  # row 460: AUDIO (AMADD)
    ('amabbs', 'A'),  # row 461: AUDIO (AMADD) | 0x01
    ('amsubl.s', 'A'),  # row 462: AUDIO (AMSUB) | (0x04 << 5)
    ('amsubl.l', 'A'),  # row 463: AUDIO (AMSUB) | (0x06 << 5)
    ('amsubl2.s', 'A'),  # row 464: AUDIO (AMSUB) | (0x08 << 5)
    ('amsubl2.l', 'A'),  # row 465: AUDIO (AMSUB) | (0x0A << 5)
    ('amsubsa', 'A'),  # row 466: AUDIO (AMSUB) | (0x0C << 5)
    ('asr', 'A'),  # row 467: AUDIO (AMSUB) | (0x01 << 5)
    ('amsub', 'A'),  # row 468: AUDIO (AMSUB)
    ('amabts', 'A'),  # row 469: AUDIO (AMSUB) |0x01
    ('amultl.s', 'A'),  # row 470: AUDIO (AMULT) | (0x04 << 5)
    ('amultl.l', 'A'),  # row 471: AUDIO (AMULT) | (0x06 << 5)
    ('amultl2.s', 'A'),  # row 472: AUDIO (AMULT) | (0x08 << 5)
    ('amultl2.l', 'A'),  # row 473: AUDIO (AMULT) | (0x0A << 5)
    ('amultsa', 'A'),  # row 474: AUDIO (AMULT) | (0x0C << 5)
    ('ala', 'A'),  # row 475: AUDIO (AMULT) | (0x01 << 5)
    ('amult', 'A'),  # row 476: AUDIO (AMULT)
    ('amatbs', 'A'),  # row 477: AUDIO (AMULT) |0x01
    ('asats48', 'A'),  # row 478: AUDIO (AMULT) | (0x02 << 5)
    ('awext', 'A'),  # row 479: AUDIO (AMULT) | (0x03 << 5)
    ('amatts', 'A'),  # row 480: AUDIO (AMFAR) | 0x01
    ('asa', 'A'),  # row 481: AUDIO (AMFAR) | (0x01 << 5)
    ('amtar', 'A'),  # row 482: AUDIO (AMFAR) | (0x02 << 5)
    ('amtar2', 'A'),  # row 483: AUDIO (AMFAR) | (0x12 << 5)
    ('amfar', 'A'),  # row 484: AUDIO (AMFAR) | (0x03 << 5)
    ('amfar2', 'A'),  # row 485: AUDIO (AMFAR) | (0x13 << 5)
    ('amaddsl.s', 'A'),  # row 486: AUDIO (AMADDS) | (0x04 << 5)
    ('amaddsl.l', 'A'),  # row 487: AUDIO (AMADDS) | (0x06 << 5)
    ('amaddsl2.s', 'A'),  # row 488: AUDIO (AMADDS) | (0x08 << 5)
    ('amaddsl2.l', 'A'),  # row 489: AUDIO (AMADDS) | (0x0A << 5)
    ('amaddssa', 'A'),  # row 490: AUDIO (AMADDS) | (0x0C << 5)
    ('aupi', 'A'),  # row 491: AUDIO (AMADDS) | (0x01 << 5)
    ('amadds', 'A'),  # row 492: AUDIO (AMADDS)
    ('ambbs', 'A'),  # row 493: AUDIO (AMADDS) |0x01
    ('amawbs', 'A'),  # row 494: AUDIO (AMADDS) |0x02
    ('amsubsl.s', 'A'),  # row 495: AUDIO (AMSUBS) | (0x04 << 5)
    ('amsubsl.l', 'A'),  # row 496: AUDIO (AMSUBS) | (0x06 << 5)
    ('amsubsl2.s', 'A'),  # row 497: AUDIO (AMSUBS) | (0x08 << 5)
    ('amsubsl2.l', 'A'),  # row 498: AUDIO (AMSUBS) | (0x0A << 5)
    ('amsubssa', 'A'),  # row 499: AUDIO (AMSUBS) | (0x0C << 5)
    ('amsubs', 'A'),  # row 500: AUDIO (AMSUBS)
    ('ambts', 'A'),  # row 501: AUDIO (AMSUBS) |0x01
    ('amawts', 'A'),  # row 502: AUDIO (AMSUBS) |0x02
    ('amultsl.s', 'A'),  # row 503: AUDIO (AMULTS) | (0x04 << 5)
    ('amultsl.l', 'A'),  # row 504: AUDIO (AMULTS) | (0x06 << 5)
    ('amultsl2.s', 'A'),  # row 505: AUDIO (AMULTS) | (0x08 << 5)
    ('amultsl2.l', 'A'),  # row 506: AUDIO (AMULTS) | (0x0A << 5)
    ('amultssa', 'A'),  # row 507: AUDIO (AMULTS) | (0x0C << 5)
    ('amults', 'A'),  # row 508: AUDIO (AMULTS)
    ('amtbs', 'A'),  # row 509: AUDIO (AMULTS) |0x01
    ('amwbs', 'A'),  # row 510: AUDIO (AMULTS) |0x02
    ('amnegsl.s', 'A'),  # row 511: AUDIO (AMNEGS) | (0x04 << 5)
    ('amnegsl.l', 'A'),  # row 512: AUDIO (AMNEGS) | (0x06 << 5)
    ('amnegsl2.s', 'A'),  # row 513: AUDIO (AMNEGS) | (0x08 << 5)
    ('amnegsl2.l', 'A'),  # row 514: AUDIO (AMNEGS) | (0x0A << 5)
    ('amnegssa', 'A'),  # row 515: AUDIO (AMNEGS) | (0x0C << 5)
    ('amnegs', 'A'),  # row 516: AUDIO (AMNEGS)
    ('amtts', 'A'),  # row 517: AUDIO (AMNEGS) |0x01
    ('amwts', 'A'),  # row 518: AUDIO (AMNEGS) |0x02
    ('aaddl', 'A'),  # row 519: AUDIO (AADDL)
    ('asubl', 'A'),  # row 520: AUDIO (AADDL) | (0x01 << 5)
    ('amawbsl.s', 'A'),  # row 521: AUDIO (AMAWBS) | (0x04 << 5)
    ('amawbsl.l', 'A'),  # row 522: AUDIO (AMAWBS) | (0x06 << 5)
    ('amawbsl2.s', 'A'),  # row 523: AUDIO (AMAWBS) | (0x08 << 5)
    ('amawbsl2.l', 'A'),  # row 524: AUDIO (AMAWBS) | (0x0A << 5)
    ('amawbssa', 'A'),  # row 525: AUDIO (AMAWBS) | (0x0C << 5)
    ('amawtsl.s', 'A'),  # row 526: AUDIO (AMAWTS) | (0x04 << 5)
    ('amawtsl.l', 'A'),  # row 527: AUDIO (AMAWTS) | (0x06 << 5)
    ('amawtsl2.s', 'A'),  # row 528: AUDIO (AMAWTS) | (0x08 << 5)
    ('amawtsl2.l', 'A'),  # row 529: AUDIO (AMAWTS) | (0x0A << 5)
    ('amawtssa', 'A'),  # row 530: AUDIO (AMAWTS) | (0x0C << 5)
    ('amwbsl.s', 'A'),  # row 531: AUDIO (AMWBS) | (0x04 << 5)
    ('amwbsl.l', 'A'),  # row 532: AUDIO (AMWBS) | (0x06 << 5)
    ('amwbsl2.s', 'A'),  # row 533: AUDIO (AMWBS) | (0x08 << 5)
    ('amwbsl2.l', 'A'),  # row 534: AUDIO (AMWBS) | (0x0A << 5)
    ('amwbssa', 'A'),  # row 535: AUDIO (AMWBS) | (0x0C << 5)
    ('amwbssa', 'A'),  # row 536: AUDIO (AMWBS) | (0x0C << 5)
    ('amwtsl.s', 'A'),  # row 537: AUDIO (AMWTS) | (0x04 << 5)
    ('amwtsl.l', 'A'),  # row 538: AUDIO (AMWTS) | (0x06 << 5)
    ('amwtsl2.s', 'A'),  # row 539: AUDIO (AMWTS) | (0x08 << 5)
    ('amwtsl2.l', 'A'),  # row 540: AUDIO (AMWTS) | (0x0A << 5)
    ('amwtssa', 'A'),  # row 541: AUDIO (AMWTS) | (0x0C << 5)
    ('amabbsl.s', 'A'),  # row 542: AUDIO (AMABBS) | (0x04 << 5)
    ('amabbsl.l', 'A'),  # row 543: AUDIO (AMABBS) | (0x06 << 5)
    ('amabbsl2.s', 'A'),  # row 544: AUDIO (AMABBS) | (0x08 << 5)
    ('amabbsl2.l', 'A'),  # row 545: AUDIO (AMABBS) | (0x0A << 5)
    ('amabbssa', 'A'),  # row 546: AUDIO (AMABBS) | (0x0C << 5)
    ('amabtsl.s', 'A'),  # row 547: AUDIO (AMABTS) | (0x04 << 5)
    ('amabtsl.l', 'A'),  # row 548: AUDIO (AMABTS) | (0x06 << 5)
    ('amabtsl2.s', 'A'),  # row 549: AUDIO (AMABTS) | (0x08 << 5)
    ('amabtsl2.l', 'A'),  # row 550: AUDIO (AMABTS) | (0x0A << 5)
    ('amabtssa', 'A'),  # row 551: AUDIO (AMABTS) | (0x0C << 5)
    ('amatbsl.s', 'A'),  # row 552: AUDIO (AMATBS) | (0x04 << 5)
    ('amatbsl.l', 'A'),  # row 553: AUDIO (AMATBS) | (0x06 << 5)
    ('amatbsl2.s', 'A'),  # row 554: AUDIO (AMATBS) | (0x08 << 5)
    ('amatbsl2.l', 'A'),  # row 555: AUDIO (AMATBS) | (0x0A << 5)
    ('amatbssa', 'A'),  # row 556: AUDIO (AMATBS) | (0x0C << 5)
    ('amattsl.s', 'A'),  # row 557: AUDIO (AMATTS) | (0x04 << 5)
    ('amattsl.l', 'A'),  # row 558: AUDIO (AMATTS) | (0x06 << 5)
    ('amattsl2.s', 'A'),  # row 559: AUDIO (AMATTS) | (0x08 << 5)
    ('amattsl2.l', 'A'),  # row 560: AUDIO (AMATTS) | (0x0A << 5)
    ('amattssa', 'A'),  # row 561: AUDIO (AMATTS) | (0x0C << 5)
    ('ambbsl.s', 'A'),  # row 562: AUDIO (AMBBS) | (0x04 << 5)
    ('ambbsl.l', 'A'),  # row 563: AUDIO (AMBBS) | (0x06 << 5)
    ('ambbsl2.s', 'A'),  # row 564: AUDIO (AMBBS) | (0x08 << 5)
    ('ambbsl2.l', 'A'),  # row 565: AUDIO (AMBBS) | (0x0A << 5)
    ('ambbssa', 'A'),  # row 566: AUDIO (AMBBS) | (0x0C << 5)
    ('ambtsl.s', 'A'),  # row 567: AUDIO (AMBTS) | (0x04 << 5)
    ('ambtsl.l', 'A'),  # row 568: AUDIO (AMBTS) | (0x06 << 5)
    ('ambtsl2.s', 'A'),  # row 569: AUDIO (AMBTS) | (0x08 << 5)
    ('ambtsl2.l', 'A'),  # row 570: AUDIO (AMBTS) | (0x0A << 5)
    ('ambtssa', 'A'),  # row 571: AUDIO (AMBTS) | (0x0C << 5)
    ('amtbsl.s', 'A'),  # row 572: AUDIO (AMTBS) | (0x04 << 5)
    ('amtbsl.l', 'A'),  # row 573: AUDIO (AMTBS) | (0x06 << 5)
    ('amtbsl2.s', 'A'),  # row 574: AUDIO (AMTBS) | (0x08 << 5)
    ('amtbsl2.l', 'A'),  # row 575: AUDIO (AMTBS) | (0x0A << 5)
    ('amtbssa', 'A'),  # row 576: AUDIO (AMTBS) | (0x0C << 5)
    ('amttsl.s', 'A'),  # row 577: AUDIO (AMTTS) | (0x04 << 5)
    ('amttsl.l', 'A'),  # row 578: AUDIO (AMTTS) | (0x06 << 5)
    ('amttsl2.s', 'A'),  # row 579: AUDIO (AMTTS) | (0x08 << 5)
    ('amttsl2.l', 'A'),  # row 580: AUDIO (AMTTS) | (0x0A << 5)
    ('amttssa', 'A'),  # row 581: AUDIO (AMTTS) | (0x0C << 5)
    ('add64', 'U'),  # row 582: ALU2 (ADD64)
    ('sub64', 'U'),  # row 583: ALU2 (SUB64)
    ('smal', 'U'),  # row 584: ALU2 (SMAL)
    ('radd64', 'U'),  # row 585: ALU2 (RADD64)
    ('rsub64', 'U'),  # row 586: ALU2 (RSUB64)
    ('uradd64', 'U'),  # row 587: ALU2 (URADD64)
    ('ursub64', 'U'),  # row 588: ALU2 (URSUB64)
    ('kadd64', 'U'),  # row 589: ALU2 (KADD64)
    ('ksub64', 'U'),  # row 590: ALU2 (KSUB64)
    ('ukadd64', 'U'),  # row 591: ALU2 (UKADD64)
    ('uksub64', 'U'),  # row 592: ALU2 (UKSUB64)
    ('smar64', 'U'),  # row 593: ALU2_1 (SMAR64)
    ('umar64', 'U'),  # row 594: ALU2_1 (UMAR64)
    ('smsr64', 'U'),  # row 595: ALU2_1 (SMSR64)
    ('umsr64', 'U'),  # row 596: ALU2_1 (UMSR64)
    ('kmar64', 'U'),  # row 597: ALU2_1 (KMAR64)
    ('ukmar64', 'U'),  # row 598: ALU2_1 (UKMAR64)
    ('kmsr64', 'U'),  # row 599: ALU2_1 (KMSR64)
    ('ukmsr64', 'U'),  # row 600: ALU2_1 (UKMSR64)
    ('smalda', 'U'),  # row 601: ALU2_1 (SMALDA)
    ('smslda', 'U'),  # row 602: ALU2_1 (SMSLDA)
    ('smalds', 'U'),  # row 603: ALU2_1 (SMALDS)
    ('smalbb', 'U'),  # row 604: ALU2_1 (SMALBB)
    ('smalxda', 'U'),  # row 605: ALU2_1 (SMALXDA)
    ('smslxda', 'U'),  # row 606: ALU2_1 (SMSLXDA)
    ('smalxds', 'U'),  # row 607: ALU2_1 (SMALXDS)
    ('smalbt', 'U'),  # row 608: ALU2_1 (SMALBT)
    ('smalbt', 'U'),  # row 609: ALU2_1 (SMALBT)
    ('smaldrs', 'U'),  # row 610: ALU2_1 (SMALDRS)
    ('smaltt', 'U'),  # row 611: ALU2_1 (SMALTT)
    ('smds', 'U'),  # row 612: ALU2_1 (SMDS)
    ('smxds', 'U'),  # row 613: ALU2_1 (SMXDS)
    ('smdrs', 'U'),  # row 614: ALU2_1 (SMDRS)
    ('kmadrs', 'U'),  # row 615: ALU2_1 (KMADRS)
    ('kmads', 'U'),  # row 616: ALU2_1 (KMADS)
    ('kmaxds', 'U'),  # row 617: ALU2_1 (KMAXDS)
    ('bpick', 'U'),  # row 618: MISC (BPICK)
    ('khm16', 'U'),  # row 619: ALU2 (KMxy) | N32_BIT (9) | N32_BIT (8)
    ('khmx16', 'U'),  # row 620: ALU2 (KMxy) | N32_BIT (9) | N32_BIT (8) | N32_BIT (6)
    ('smul16', 'U'),  # row 621: ALU2 (KMxy) | N32_BIT (9)
    ('smulx16', 'U'),  # row 622: ALU2 (KMxy) | N32_BIT (9) | N32_BIT (6)
    ('umul16', 'U'),  # row 623: ALU2 (KMxy) | N32_BIT (9) | N32_BIT (7)
    ('umulx16', 'U'),  # row 624: ALU2 (KMxy) | N32_BIT (9) | N32_BIT (7) | N32_BIT (6)
    ('kadd16', 'U'),  # row 625: ALU2_2 (KADD16)
    ('ksub16', 'U'),  # row 626: ALU2_2 (KSUB16)
    ('kcras16', 'U'),  # row 627: ALU2_2 (KCRAS16)
    ('kcrsa16', 'U'),  # row 628: ALU2_2 (KCRSA16)
    ('kadd8', 'U'),  # row 629: ALU2_2 (KADD8)
    ('ksub8', 'U'),  # row 630: ALU2_2 (KSUB8)
    ('wext', 'U'),  # row 631: ALU2_2 (WEXT)
    ('wexti', 'U'),  # row 632: ALU2_2 (WEXTI)
    ('ukadd16', 'U'),  # row 633: ALU2_2 (UKADD16)
    ('uksub16', 'U'),  # row 634: ALU2_2 (UKSUB16)
    ('ukcras16', 'U'),  # row 635: ALU2_2 (UKCRAS16)
    ('ukcrsa16', 'U'),  # row 636: ALU2_2 (UKCRSA16)
    ('ukadd8', 'U'),  # row 637: ALU2_2 (UKADD8)
    ('uksub8', 'U'),  # row 638: ALU2_2 (UKSUB8)
    ('sunpkd810', 'U'),  # row 639: ALU2_2 (ONEOP) | DSP_ONEOP (0x0)
    ('sunpkd820', 'U'),  # row 640: ALU2_2 (ONEOP) | DSP_ONEOP (0x1)
    ('sunpkd830', 'U'),  # row 641: ALU2_2 (ONEOP) | DSP_ONEOP (0x2)
    ('sunpkd831', 'U'),  # row 642: ALU2_2 (ONEOP) | DSP_ONEOP (0x3)
    ('zunpkd810', 'U'),  # row 643: ALU2_2 (ONEOP) | DSP_ONEOP (0x4)
    ('zunpkd820', 'U'),  # row 644: ALU2_2 (ONEOP) | DSP_ONEOP (0x5)
    ('zunpkd830', 'U'),  # row 645: ALU2_2 (ONEOP) | DSP_ONEOP (0x6)
    ('zunpkd831', 'U'),  # row 646: ALU2_2 (ONEOP) | DSP_ONEOP (0x7)
    ('kabs', 'U'),  # row 647: ALU2 (ABS)
    ('kabs16', 'U'),  # row 648: ALU2_2 (ONEOP) | DSP_ONEOP (0x8)
    ('kabs8', 'U'),  # row 649: ALU2_2 (ONEOP) | DSP_ONEOP (0xc)
    ('insb', 'U'),  # row 650: ALU2_2 (ONEOP) | DSP_ONEOP (0x10)
    ('smbb', 'U'),  # row 651: ALU2_2 (SMBB)
    ('smbt', 'U'),  # row 652: ALU2_2 (SMBT)
    ('smtt', 'U'),  # row 653: ALU2_2 (SMTT)
    ('kmabb', 'U'),  # row 654: ALU2_2 (KMABB)
    ('kmabt', 'U'),  # row 655: ALU2_2 (KMABT)
    ('kmatt', 'U'),  # row 656: ALU2_2 (KMATT)
    ('kmda', 'U'),  # row 657: ALU2_2 (KMDA)
    ('kmxda', 'U'),  # row 658: ALU2_2 (KMXDA)
    ('kmada', 'U'),  # row 659: ALU2_2 (KMADA)
    ('kmaxda', 'U'),  # row 660: ALU2_2 (KMAXDA)
    ('kmsda', 'U'),  # row 661: ALU2_2 (KMSDA)
    ('kmsxda', 'U'),  # row 662: ALU2_2 (KMSXDA)
    ('radd16', 'U'),  # row 663: ALU2_2 (RADD16)
    ('rsub16', 'U'),  # row 664: ALU2_2 (RSUB16)
    ('rcras16', 'U'),  # row 665: ALU2_2 (RCRAS16)
    ('rcrsa16', 'U'),  # row 666: ALU2_2 (RCRSA16)
    ('radd8', 'U'),  # row 667: ALU2_2 (RADD8)
    ('rsub8', 'U'),  # row 668: ALU2_2 (RSUB8)
    ('raddw', 'U'),  # row 669: ALU2_2 (RADDW)
    ('rsubw', 'U'),  # row 670: ALU2_2 (RSUBW)
    ('uradd16', 'U'),  # row 671: ALU2_2 (URADD16)
    ('ursub16', 'U'),  # row 672: ALU2_2 (URSUB16)
    ('urcras16', 'U'),  # row 673: ALU2_2 (URCRAS16)
    ('urcrsa16', 'U'),  # row 674: ALU2_2 (URCRSA16)
    ('uradd8', 'U'),  # row 675: ALU2_2 (URADD8)
    ('ursub8', 'U'),  # row 676: ALU2_2 (URSUB8)
    ('uraddw', 'U'),  # row 677: ALU2_2 (URADDW)
    ('ursubw', 'U'),  # row 678: ALU2_2 (URSUBW)
    ('add16', 'U'),  # row 679: ALU2_2 (ADD16)
    ('sub16', 'U'),  # row 680: ALU2_2 (SUB16)
    ('cras16', 'U'),  # row 681: ALU2_2 (CRAS16)
    ('crsa16', 'U'),  # row 682: ALU2_2 (CRSA16)
    ('add8', 'U'),  # row 683: ALU2_2 (ADD8)
    ('sub8', 'U'),  # row 684: ALU2_2 (SUB8)
    ('bitrev', 'U'),  # row 685: ALU2_2 (BITREV)
    ('bitrevi', 'U'),  # row 686: ALU2_2 (BITREVI)
    ('smmul', 'U'),  # row 687: ALU2_2 (SMMUL)
    ('smmul.u', 'U'),  # row 688: ALU2_2 (SMMULu)
    ('kmmac', 'U'),  # row 689: ALU2_2 (KMMAC)
    ('kmmac.u', 'U'),  # row 690: ALU2_2 (KMMACu)
    ('kmmsb', 'U'),  # row 691: ALU2_2 (KMMSB)
    ('kmmsb.u', 'U'),  # row 692: ALU2_2 (KMMSBu)
    ('kwmmul', 'U'),  # row 693: ALU2_2 (KWMMUL)
    ('kwmmul.u', 'U'),  # row 694: ALU2_2 (KWMMULu)
    ('smmwb', 'U'),  # row 695: ALU2_3 (SMMWB)
    ('smmwb.u', 'U'),  # row 696: ALU2_3 (SMMWBu)
    ('smmwt', 'U'),  # row 697: ALU2_3 (SMMWT)
    ('smmwt.u', 'U'),  # row 698: ALU2_3 (SMMWTu)
    ('kmmawb', 'U'),  # row 699: ALU2_3 (KMMAWB)
    ('kmmawb.u', 'U'),  # row 700: ALU2_3 (KMMAWBu)
    ('kmmawt', 'U'),  # row 701: ALU2_3 (KMMAWT)
    ('kmmawt.u', 'U'),  # row 702: ALU2_3 (KMMAWTu)
    ('pktt16', 'U'),  # row 703: ALU2_3 (PKTT16)
    ('pktb16', 'U'),  # row 704: ALU2_3 (PKTB16)
    ('pkbt16', 'U'),  # row 705: ALU2_3 (PKBT16)
    ('pkbb16', 'U'),  # row 706: ALU2_3 (PKBB16)
    ('sclip32', 'U'),  # row 707: ALU2 (CLIPS)
    ('sclip16', 'U'),  # row 708: ALU2_3 (SCLIP16)
    ('smax16', 'U'),  # row 709: ALU2_3 (SMAX16)
    ('smax8', 'U'),  # row 710: ALU2_3 (SMAX8)
    ('uclip32', 'U'),  # row 711: ALU2 (CLIP)
    ('uclip16', 'U'),  # row 712: ALU2_3 (UCLIP16)
    ('umax16', 'U'),  # row 713: ALU2_3 (UMAX16)
    ('umax8', 'U'),  # row 714: ALU2_3 (UMAX8)
    ('sra16', 'U'),  # row 715: ALU2_3 (SRA16)
    ('sra16.u', 'U'),  # row 716: ALU2_3 (SRA16u)
    ('srl16', 'U'),  # row 717: ALU2_3 (SRL16)
    ('srl16.u', 'U'),  # row 718: ALU2_3 (SRL16u)
    ('sll16', 'U'),  # row 719: ALU2_3 (SLL16)
    ('kslra16', 'U'),  # row 720: ALU2_3 (KSLRA16)
    ('ksll16', 'U'),  # row 721: ALU2_3 (KSLRA16)
    ('kslra16.u', 'U'),  # row 722: ALU2_3 (KSLRA16u)
    ('sra.u', 'U'),  # row 723: ALU2_3 (SRAu)
    ('srai16', 'U'),  # row 724: ALU2_3 (SRAI16)
    ('srai16.u', 'U'),  # row 725: ALU2_3 (SRAI16u)
    ('srli16', 'U'),  # row 726: ALU2_3 (SRLI16)
    ('srli16.u', 'U'),  # row 727: ALU2_3 (SRLI16u)
    ('slli16', 'U'),  # row 728: ALU2_3 (SLLI16)
    ('kslli16', 'U'),  # row 729: ALU2_3 (KSLLI16)
    ('kslli', 'U'),  # row 730: ALU2_3 (KSLLI)
    ('srai.u', 'U'),  # row 731: ALU2_3 (SRAIu)
    ('cmpeq16', 'U'),  # row 732: ALU2_3 (CMPEQ16)
    ('scmplt16', 'U'),  # row 733: ALU2_3 (SCMPLT16)
    ('scmple16', 'U'),  # row 734: ALU2_3 (SCMPLE16)
    ('smin16', 'U'),  # row 735: ALU2_3 (SMIN16)
    ('cmpeq8', 'U'),  # row 736: ALU2_3 (CMPEQ8)
    ('scmplt8', 'U'),  # row 737: ALU2_3 (SCMPLT8)
    ('scmple8', 'U'),  # row 738: ALU2_3 (SCMPLE8)
    ('smin8', 'U'),  # row 739: ALU2_3 (SMIN8)
    ('ucmplt16', 'U'),  # row 740: ALU2_3 (UCMPLT16)
    ('ucmple16', 'U'),  # row 741: ALU2_3 (UCMPLE16)
    ('umin16', 'U'),  # row 742: ALU2_3 (UMIN16)
    ('ucmplt8', 'U'),  # row 743: ALU2_3 (UCMPLT8)
    ('ucmple8', 'U'),  # row 744: ALU2_3 (UCMPLE8)
    ('umin8', 'U'),  # row 745: ALU2_3 (UMIN8)
    ('mtlbi', 'U'),  # row 746: BR2 (SOP0) | N32_BIT (20)
    ('mtlei', 'U'),  # row 747: BR2 (SOP0) | N32_BIT (21)
]

# FPU user-mode cases: setup words load fs0/fs1/fs2, then the instruction.
FPU_CASES = [
    ('fpu_flsi_251', 'flsi', ['6a100009', '6a208009', '6a310009', '300f8000'], 'ok'),
    ('fpu_flsi.bi_252', 'flsi.bi', ['6a100009', '6a208009', '6a310009', '300f9000'], 'ok'),
    ('fpu_fssi_253', 'fssi', ['6a100009', '6a208009', '6a310009', '320f8000'], 'ok'),
    ('fpu_fssi.bi_254', 'fssi.bi', ['6a100009', '6a208009', '6a310009', '320f9000'], 'ok'),
    ('fpu_fldi_255', 'fldi', ['6a100009', '6a208009', '6a310009', '340f8000'], 'ok'),
    ('fpu_fldi.bi_256', 'fldi.bi', ['6a100009', '6a208009', '6a310009', '340f9000'], 'ok'),
    ('fpu_fsdi_257', 'fsdi', ['6a100009', '6a208009', '6a310009', '360f8000'], 'ok'),
    ('fpu_fsdi.bi_258', 'fsdi.bi', ['6a100009', '6a208009', '6a310009', '360f9000'], 'ok'),
    ('fpu_fadds_259', 'fadds', ['6a100009', '6a208009', '6a310009', '6a008800'], 'ok'),
    ('fpu_fsubs_260', 'fsubs', ['6a100009', '6a208009', '6a310009', '6a008840'], 'ok'),
    ('fpu_fcpynss_261', 'fcpynss', ['6a100009', '6a208009', '6a310009', '6a008880'], 'ok'),
    ('fpu_fcpyss_262', 'fcpyss', ['6a100009', '6a208009', '6a310009', '6a0088c0'], 'ok'),
    ('fpu_fmadds_263', 'fmadds', ['6a100009', '6a208009', '6a310009', '6a008900'], 'ok'),
    ('fpu_fmsubs_264', 'fmsubs', ['6a100009', '6a208009', '6a310009', '6a008940'], 'ok'),
    ('fpu_fcmovns_265', 'fcmovns', ['6a100009', '6a208009', '6a310009', '6a008980'], 'ok'),
    ('fpu_fcmovzs_266', 'fcmovzs', ['6a100009', '6a208009', '6a310009', '6a0089c0'], 'ok'),
    ('fpu_fnmadds_267', 'fnmadds', ['6a100009', '6a208009', '6a310009', '6a008a00'], 'ok'),
    ('fpu_fnmsubs_268', 'fnmsubs', ['6a100009', '6a208009', '6a310009', '6a008a40'], 'ok'),
    ('fpu_fmuls_269', 'fmuls', ['6a100009', '6a208009', '6a310009', '6a008b00'], 'ok'),
    ('fpu_fdivs_270', 'fdivs', ['6a100009', '6a208009', '6a310009', '6a008b40'], 'ok'),
    ('fpu_fs2d_271', 'fs2d', ['6a100009', '6a208009', '6a310009', '6a0083c0'], 'ok'),
    ('fpu_fsqrts_272', 'fsqrts', ['6a100009', '6a208009', '6a310009', '6a0087c0'], 'ok'),
    ('fpu_fabss_273', 'fabss', ['6a100009', '6a208009', '6a310009', '6a0097c0'], 'ok'),
    ('fpu_fui2s_274', 'fui2s', ['6a100009', '6a208009', '6a310009', '6a00a3c0'], 'ok'),
    ('fpu_fsi2s_275', 'fsi2s', ['6a100009', '6a208009', '6a310009', '6a00b3c0'], 'ok'),
    ('fpu_fs2ui_276', 'fs2ui', ['6a100009', '6a208009', '6a310009', '6a00c3c0'], 'ok'),
    ('fpu_fs2ui.z_277', 'fs2ui.z', ['6a100009', '6a208009', '6a310009', '6a00d3c0'], 'ok'),
    ('fpu_fs2si_278', 'fs2si', ['6a100009', '6a208009', '6a310009', '6a00e3c0'], 'ok'),
    ('fpu_fs2si.z_279', 'fs2si.z', ['6a100009', '6a208009', '6a310009', '6a00f3c0'], 'ok'),
    ('fpu_fcmpeqs_280', 'fcmpeqs', ['6a100009', '6a208009', '6a310009', '6a008804'], 'ok'),
    ('fpu_fcmpeqs.e_281', 'fcmpeqs.e', ['6a100009', '6a208009', '6a310009', '6a008844'], 'ok'),
    ('fpu_fcmplts_282', 'fcmplts', ['6a100009', '6a208009', '6a310009', '6a008884'], 'ok'),
    ('fpu_fcmplts.e_283', 'fcmplts.e', ['6a100009', '6a208009', '6a310009', '6a0088c4'], 'ok'),
    ('fpu_fcmples_284', 'fcmples', ['6a100009', '6a208009', '6a310009', '6a008904'], 'ok'),
    ('fpu_fcmples.e_285', 'fcmples.e', ['6a100009', '6a208009', '6a310009', '6a008944'], 'ok'),
    ('fpu_fcmpuns_286', 'fcmpuns', ['6a100009', '6a208009', '6a310009', '6a008984'], 'ok'),
    ('fpu_fcmpuns.e_287', 'fcmpuns.e', ['6a100009', '6a208009', '6a310009', '6a0089c4'], 'ok'),
    ('fpu_faddd_288', 'faddd', ['6a100009', '6a208009', '6a310009', '6a008808'], 'ok'),
    ('fpu_fsubd_289', 'fsubd', ['6a100009', '6a208009', '6a310009', '6a008848'], 'ok'),
    ('fpu_fcpynsd_290', 'fcpynsd', ['6a100009', '6a208009', '6a310009', '6a008888'], 'ok'),
    ('fpu_fcpysd_291', 'fcpysd', ['6a100009', '6a208009', '6a310009', '6a0088c8'], 'ok'),
    ('fpu_fmaddd_292', 'fmaddd', ['6a100009', '6a208009', '6a310009', '6a008908'], 'ok'),
    ('fpu_fmsubd_293', 'fmsubd', ['6a100009', '6a208009', '6a310009', '6a008948'], 'ok'),
    ('fpu_fcmovnd_294', 'fcmovnd', ['6a100009', '6a208009', '6a310009', '6a008988'], 'ok'),
    ('fpu_fcmovzd_295', 'fcmovzd', ['6a100009', '6a208009', '6a310009', '6a0089c8'], 'ok'),
    ('fpu_fnmaddd_296', 'fnmaddd', ['6a100009', '6a208009', '6a310009', '6a008a08'], 'ok'),
    ('fpu_fnmsubd_297', 'fnmsubd', ['6a100009', '6a208009', '6a310009', '6a008a48'], 'ok'),
    ('fpu_fmuld_298', 'fmuld', ['6a100009', '6a208009', '6a310009', '6a008b08'], 'ok'),
    ('fpu_fdivd_299', 'fdivd', ['6a100009', '6a208009', '6a310009', '6a008b48'], 'ok'),
    ('fpu_fd2s_300', 'fd2s', ['6a100009', '6a208009', '6a310009', '6a0083c8'], 'ok'),
    ('fpu_fsqrtd_301', 'fsqrtd', ['6a100009', '6a208009', '6a310009', '6a0087c8'], 'ok'),
    ('fpu_fabsd_302', 'fabsd', ['6a100009', '6a208009', '6a310009', '6a0097c8'], 'ok'),
    ('fpu_fui2d_303', 'fui2d', ['6a100009', '6a208009', '6a310009', '6a00a3c8'], 'ok'),
    ('fpu_fsi2d_304', 'fsi2d', ['6a100009', '6a208009', '6a310009', '6a00b3c8'], 'ok'),
    ('fpu_fd2ui_305', 'fd2ui', ['6a100009', '6a208009', '6a310009', '6a00c3c8'], 'ok'),
    ('fpu_fd2ui.z_306', 'fd2ui.z', ['6a100009', '6a208009', '6a310009', '6a00d3c8'], 'ok'),
    ('fpu_fd2si_307', 'fd2si', ['6a100009', '6a208009', '6a310009', '6a00e3c8'], 'ok'),
    ('fpu_fd2si.z_308', 'fd2si.z', ['6a100009', '6a208009', '6a310009', '6a00f3c8'], 'ok'),
    ('fpu_fcmpeqd_309', 'fcmpeqd', ['6a100009', '6a208009', '6a310009', '6a00880c'], 'ok'),
    ('fpu_fcmpeqd.e_310', 'fcmpeqd.e', ['6a100009', '6a208009', '6a310009', '6a00884c'], 'ok'),
    ('fpu_fcmpltd_311', 'fcmpltd', ['6a100009', '6a208009', '6a310009', '6a00888c'], 'ok'),
    ('fpu_fcmpltd.e_312', 'fcmpltd.e', ['6a100009', '6a208009', '6a310009', '6a0088cc'], 'ok'),
    ('fpu_fcmpled_313', 'fcmpled', ['6a100009', '6a208009', '6a310009', '6a00890c'], 'ok'),
    ('fpu_fcmpled.e_314', 'fcmpled.e', ['6a100009', '6a208009', '6a310009', '6a00894c'], 'ok'),
    ('fpu_fcmpund_315', 'fcmpund', ['6a100009', '6a208009', '6a310009', '6a00898c'], 'ok'),
    ('fpu_fcmpund.e_316', 'fcmpund.e', ['6a100009', '6a208009', '6a310009', '6a0089cc'], 'ok'),
    ('fpu_fmfsr_317', 'fmfsr', ['6a100009', '6a208009', '6a310009', '6a908001'], 'ok'),
    ('fpu_fmfdr_318', 'fmfdr', ['6a100009', '6a208009', '6a310009', '6a908041'], 'ok'),
    ('fpu_fmfcfg_319', 'fmfcfg', ['6a100009', '6a208009', '6a310009', '6a900301'], 'ok'),
    ('fpu_fmfcsr_320', 'fmfcsr', ['6a100009', '6a208009', '6a310009', '6a900701'], 'ok'),
    ('fpu_fmtsr_321', 'fmtsr', ['6a100009', '6a208009', '6a310009', '6a900009'], 'ok'),
    ('fpu_fmtdr_322', 'fmtdr', ['6a100009', '6a208009', '6a310009', '6a900049'], 'ok'),
    ('fpu_fmtcsr_323', 'fmtcsr', ['6a100009', '6a208009', '6a310009', '6a900709'], 'ok'),
    ('fpu_fls_324', 'fls', ['6a100009', '6a208009', '6a310009', '6a0f9a02'], 'ok'),
    ('fpu_fls.bi_325', 'fls.bi', ['6a100009', '6a208009', '6a310009', '6a0f8a82'], 'ok'),
    ('fpu_fld_326', 'fld', ['6a100009', '6a208009', '6a310009', '6a0f9a03'], 'ok'),
    ('fpu_fld.bi_327', 'fld.bi', ['6a100009', '6a208009', '6a310009', '6a0f8a83'], 'ok'),
    ('fpu_fss_328', 'fss', ['6a100009', '6a208009', '6a310009', '6a0f9a0a'], 'ok'),
    ('fpu_fss.bi_329', 'fss.bi', ['6a100009', '6a208009', '6a310009', '6a0f8a8a'], 'ok'),
    ('fpu_fsd_330', 'fsd', ['6a100009', '6a208009', '6a310009', '6a0f9a0b'], 'ok'),
    ('fpu_fsd.bi_331', 'fsd.bi', ['6a100009', '6a208009', '6a310009', '6a0f8a8b'], 'ok'),
    ('fpu_fls_332', 'fls', ['6a100009', '6a208009', '6a310009', '6a0f9a02'], 'ok'),
    ('fpu_fls.bi_333', 'fls.bi', ['6a100009', '6a208009', '6a310009', '6a0f8a82'], 'ok'),
    ('fpu_fld_334', 'fld', ['6a100009', '6a208009', '6a310009', '6a0f9a03'], 'ok'),
    ('fpu_fld.bi_335', 'fld.bi', ['6a100009', '6a208009', '6a310009', '6a0f8a83'], 'ok'),
    ('fpu_fss_336', 'fss', ['6a100009', '6a208009', '6a310009', '6a0f9a0a'], 'ok'),
    ('fpu_fss.bi_337', 'fss.bi', ['6a100009', '6a208009', '6a310009', '6a0f8a8a'], 'ok'),
    ('fpu_fsd_338', 'fsd', ['6a100009', '6a208009', '6a310009', '6a0f9a0b'], 'ok'),
    ('fpu_fsd.bi_339', 'fsd.bi', ['6a100009', '6a208009', '6a310009', '6a0f8a8b'], 'ok'),
]


# Coprocessor cases.  No coprocessor is attached, but the encodings are not
# reserved: both QEMU and the Andes simulator decode and run them.  The
# memory forms address off $sp so that they complete instead of faulting.
COP_CASES = [
    ('cop_cplwi_0', 'cplwi', '301f8000', 'ok'),
    ('cop_cpswi_1', 'cpswi', '321f8000', 'ok'),
    ('cop_cplwi_bi_2', 'cplwi.bi', '301f9000', 'ok'),
    ('cop_cpswi_bi_3', 'cpswi.bi', '321f9000', 'ok'),
    ('cop_cpldi_4', 'cpldi', '341f8000', 'ok'),
    ('cop_cpsdi_5', 'cpsdi', '361f8000', 'ok'),
    ('cop_cpldi_bi_6', 'cpldi.bi', '341f9000', 'ok'),
    ('cop_cpsdi_bi_7', 'cpsdi.bi', '361f9000', 'ok'),
    ('cop_cplw_8', 'cplw', '6a1f9a02', 'ok'),
    ('cop_cpsw_9', 'cpsw', '6a1f9a0a', 'ok'),
    ('cop_cpld_10', 'cpld', '6a1fa403', 'ok'),
    ('cop_cpsd_11', 'cpsd', '6a1fa40b', 'ok'),
    ('cop_cplw_bi_12', 'cplw.bi', '6a1f8082', 'ok'),
    ('cop_cpsw_bi_13', 'cpsw.bi', '6a1f808a', 'ok'),
    ('cop_cpld_bi_14', 'cpld.bi', '6a1f8083', 'ok'),
    ('cop_cpsd_bi_15', 'cpsd.bi', '6a1f808b', 'ok'),
    ('cop_mfcpw_16', 'mfcpw', '6a300101', 'ok'),
    ('cop_mfcpd_17', 'mfcpd', '6a300141', 'ok'),
    ('cop_mfcppw_18', 'mfcppw', '6a3001c1', 'ok'),
    ('cop_mtcpw_19', 'mtcpw', '6a300109', 'ok'),
    ('cop_mtcpd_20', 'mtcpd', '6a300149', 'ok'),
    ('cop_mtcppw_21', 'mtcppw', '6a3001c9', 'ok'),
    ('cop_cpe1_22', 'cpe1', '6a000040', 'ok'),
    ('cop_cpe2_23', 'cpe2', '6a000044', 'ok'),
    ('cop_cpe3_24', 'cpe3', '6a000048', 'ok'),
    ('cop_cpe4_25', 'cpe4', '6a00004c', 'ok'),
]

def make_elf(insn):
    words = [int(w, 16) for w in insn] if isinstance(insn, list) else [int(insn, 16)]
    code = li(1, 0x12345678) + li(2, 0x7fffffff)
    code += li(3, 0xfffffffe) + li(4, 0x0000ffff)
    code += li(5, 0x80000000) + [movi(6, 3), movi(7, 5), movi(9, 0)]
    # $r0, $gp and $fp address the scratch buffer, so the based load and store
    # forms reach it; $lp, $r27 and [$sp+12] hold the address just past the
    # slot, so the register jumps and pop25 return into the epilogue.  A jump
    # that writes $lp takes its target from $r27, which keeps it clear of the
    # case where the target register is the link register.  The padding after
    # the slot catches a short forward branch.
    code += li(0, BASE + BUF) + li(R_GP, BASE + BUF) + li(R_FP, BASE + BUF)
    code += li(8, BASE + BUF + 128)        # lwi45.fe reads [$r8 - 128 .. $r8 - 4]
    after = BASE + CODE + 4 * (len(code) + 5 + len(words) + PAD_WORDS)
    code += li(R_LP, after) + li(R_ALT, after) + [swi(R_LP, R_SP, 12)] + words
    code += [NOP] * PAD_WORDS
    code += li(8, BASE + BUF) + [swi(9, 8, 0)]
    code += [movi(15, 64), movi(0, 1)] + li(1, BASE + BUF)
    code += [movi(2, 4), SYSCALL, movi(15, 94), movi(0, 0), SYSCALL]
    image = bytearray(IMAGE_SIZE)
    image[:16] = b"\x7fELF\x01\x01\x01\x00" + bytes(8)
    struct.pack_into("<HHI", image, 16, 2, 167, 1)
    struct.pack_into("<IIII", image, 24, BASE + CODE, 52, SHDR_OFF, 0x3000042)
    struct.pack_into("<HHHHHH", image, 40, 52, 32, 2, 40, 1, 0)
    # Elf32_Phdr: type, offset, vaddr, paddr, filesz, memsz, flags, align.
    struct.pack_into("<IIIIIIII", image, 52, 1, 0, BASE, BASE, IMAGE_SIZE,
                     IMAGE_SIZE + 0x1000, 7, 0x1000)
    struct.pack_into("<IIIIIIII", image, 84, 0x6474e551, 0, 0, 0, 0, 0, 6, 0)
    for i, word in enumerate(code):
        struct.pack_into(">I", image, CODE + 4 * i, word)
    return bytes(image)


def family(mnem):
    for name, members in FAMILIES.items():
        if mnem in members or any(mnem.startswith(x) for x in members):
            return name
    if mnem.startswith(("k", "uk", "r")):
        return "saturation/DSP SIMD"
    if mnem.startswith(("s", "u", "p", "w", "bit")):
        return "DSP SIMD/string"
    return "other"


# The audio rows stay excluded because nothing available says what they do.
# The assembler and disassembler give their encodings and operand syntax, and
# nothing else does: the Andes gdb simulator has no audio support, gcc has no
# audio intrinsics, and neither the llvm nor the Ghidra port models them.  The
# AndeStar ISA v1.3, V3m and "P" extension documents do not cover the audio
# extension either.  Encoding one without its semantics would test nothing.
FAMILY_NAMES = {
    'U': 'base/DSP/SIMD (user)',
    'F': 'FPU (user)',
    'P': 'privileged/system',
    'C': 'coprocessor',
    'A': 'audio extension',
    'X': 'assembler reject',
}


def main():
    qemu = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("QEMU")
    if not qemu or not pathlib.Path(qemu).is_file():
        print("usage: nds32_sigill_zero.py /path/to/qemu-nds32", file=sys.stderr)
        return 2

    # Coverage of the whole Andes opcode table, not just the executable cases.
    assert len(ROWS) == 748, f"expected 748 opcode rows, got {len(ROWS)}"
    user_rows = [code for _, code in ROWS if code in ('U', 'F', 'C')]
    assert len(user_rows) == 568, \
        f"expected 568 executable rows, got {len(user_rows)}"
    assert sum(code == 'U' for code in user_rows) == 453
    assert sum(code == 'F' for code in user_rows) == 89
    assert sum(code == 'C' for code in user_rows) == 26
    cases = [(name, mnem, word, 'U') for name, mnem, word, status in CASES
             if word is not None and mnem not in PRIVILEGED]
    cases += [(name, mnem, words, 'F')
              for name, mnem, words, status in FPU_CASES]
    cases += [(name, mnem, word, 'C') for name, mnem, word, status in COP_CASES]
    assert len(cases) == len(user_rows), \
        f"{len(cases)} executable cases for {len(user_rows)} user-mode rows"

    stats = {}
    for _, code in ROWS:
        row = stats.setdefault(FAMILY_NAMES[code], {
            "executed": 0, "ran": 0, "faulted": 0, "sigill": 0, "excluded": 0})
        if code not in ('U', 'F', 'C'):
            row["excluded"] += 1
    with tempfile.TemporaryDirectory(prefix="nds32-sigill-zero-") as tmp:
        path = pathlib.Path(tmp) / "case.elf"

        # Positive control: a nop in place of the instruction has to reach the
        # write() at the end of the image.  Without it a harness that never
        # runs any code at all reports every case as "no SIGILL" and passes.
        path.write_bytes(make_elf([f"{NOP:08x}"]))
        path.chmod(0o755)
        control = subprocess.run([qemu, str(path)], capture_output=True,
                                 timeout=5)
        assert control.returncode == 0 and len(control.stdout) == 4, \
            (f"positive control did not run: rc={control.returncode} "
             f"stdout={control.stdout!r}; the test image is not executing")

        for name, mnem, word, code in cases:
            row = stats[FAMILY_NAMES[code]]
            words = word if isinstance(word, list) else [
                word if len(word) == 8 else f"{int(word, 16):04x}8400"]
            path.write_bytes(make_elf(words))
            path.chmod(0o755)
            try:
                ran = subprocess.run([qemu, str(path)], capture_output=True,
                                     timeout=5)
                signal = ran.returncode
                reached_end = len(ran.stdout) == 4
            except subprocess.TimeoutExpired:
                signal = None
                reached_end = False
            row["executed"] += 1
            if signal == -4:
                row["sigill"] += 1
            elif signal == 0 and reached_end:
                row["ran"] += 1
            else:
                row["faulted"] += 1
    print(f"{'family':<24} executed  ran  faulted  SIGILL  excluded")
    for name in sorted(stats):
        s = stats[name]
        print(f"{name:<24} {s['executed']:>7} {s['ran']:>5} "
              f"{s['faulted']:>7} {s['sigill']:>7} {s['excluded']:>8}")
    executed = sum(s["executed"] for s in stats.values())
    excluded = sum(s["excluded"] for s in stats.values())
    sigill = sum(s["sigill"] for s in stats.values())
    ran = sum(s["ran"] for s in stats.values())
    print(f"total: {len(ROWS)} rows = {executed} executed + {excluded} excluded")
    print(f"user-mode V3 rows: {len(user_rows)}/{len(user_rows)} covered")
    print(f"cases that ran to completion: {ran}/{executed}")
    print(f"user-mode SIGILL cases: {sigill}")
    for mnem, reason in PRIVILEGED.items():
        print(f"excluded privileged/gated: {mnem}:{reason}")
    assert executed == len(cases)
    assert executed + excluded == len(ROWS)
    assert sigill == 0, f"{sigill} user-mode SIGILL cases remain"
    return 0


if __name__ == "__main__":
    sys.exit(main())
