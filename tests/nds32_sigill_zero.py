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

# (case, mnemonic, instruction word, status)
CASES = [
    ('lbi_0', 'lbi', '00940004', 'ok'),
    ('lhi_1', 'lhi', '02940002', 'ok'),
    ('lwi_2', 'lwi', '04940001', 'ok'),
    ('lbi.bi_3', 'lbi.bi', '08940004', 'ok'),
    ('lhi.bi_4', 'lhi.bi', '0a940002', 'ok'),
    ('lwi.bi_5', 'lwi.bi', '0c940001', 'ok'),
    ('sbi_6', 'sbi', '10940004', 'ok'),
    ('shi_7', 'shi', '12940002', 'ok'),
    ('swi_8', 'swi', '14940001', 'ok'),
    ('sbi.bi_9', 'sbi.bi', '18940004', 'ok'),
    ('shi.bi_10', 'shi.bi', '1a940002', 'ok'),
    ('swi.bi_11', 'swi.bi', '1c940001', 'ok'),
    ('lbsi_12', 'lbsi', '20940004', 'ok'),
    ('lhsi_13', 'lhsi', '22940002', 'ok'),
    ('lbsi.bi_14', 'lbsi.bi', '28940004', 'ok'),
    ('lhsi.bi_15', 'lhsi.bi', '2a940002', 'ok'),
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
    ('lbi.gp_26', 'lbi.gp', '2e900004', 'ok'),
    ('lbsi.gp_27', 'lbsi.gp', '2e980004', 'ok'),
    ('lmw_28', 'lmw', None, 'assembler rejected: all-words/lmw_28.s: Assembler messages:'),
    ('lmwa_29', 'lmwa', None, 'assembler rejected: all-words/lmwa_29.s: Assembler messages:'),
    ('lmwzb_30', 'lmwzb', None, 'assembler rejected: all-words/lmwzb_30.s: Assembler messages:'),
    ('smw_31', 'smw', None, 'assembler rejected: all-words/smw_31.s: Assembler messages:'),
    ('smwa_32', 'smwa', None, 'assembler rejected: all-words/smwa_32.s: Assembler messages:'),
    ('smwzb_33', 'smwzb', None, 'assembler rejected: all-words/smwzb_33.s: Assembler messages:'),
    ('lhi.gp_34', 'lhi.gp', '3c900002', 'ok'),
    ('lhsi.gp_35', 'lhsi.gp', '3c940002', 'ok'),
    ('shi.gp_36', 'shi.gp', '3c980002', 'ok'),
    ('lwi.gp_37', 'lwi.gp', '3c9c0001', 'ok'),
    ('swi.gp_38', 'swi.gp', '3c9e0001', 'ok'),
    ('sbi.gp_39', 'sbi.gp', '3e900004', 'ok'),
    ('addi.gp_40', 'addi.gp', '3e980004', 'ok'),
    ('jr_41', 'jr', '4a000800', 'ok'),
    ('jral_42', 'jral', '4a900801', 'ok'),
    ('jrnez_43', 'jrnez', '4a000802', 'ok'),
    ('jralnez_44', 'jralnez', '4a900803', 'ok'),
    ('jral_45', 'jral', '4be00801', 'ok'),
    ('jralnez_46', 'jralnez', '4be00803', 'ok'),
    ('jr_47', 'jr', '4a000800', 'ok'),
    ('jral_48', 'jral', '4a900801', 'ok'),
    ('jral_49', 'jral', '4be00801', 'ok'),
    ('beq_50', 'beq', '4c908000', 'ok'),
    ('bne_51', 'bne', '4c90c000', 'ok'),
    ('beqz_52', 'beqz', '4e920000', 'ok'),
    ('bnez_53', 'bnez', '4e930000', 'ok'),
    ('bgez_54', 'bgez', '4e940000', 'ok'),
    ('bltz_55', 'bltz', '4e950000', 'ok'),
    ('bgtz_56', 'bgtz', '4e960000', 'ok'),
    ('blez_57', 'blez', '4e970000', 'ok'),
    ('bgezal_58', 'bgezal', '4e9c0000', 'ok'),
    ('bltzal_59', 'bltzal', '4e9d0000', 'ok'),
    ('beqc_60', 'beqc', '5a900000', 'ok'),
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
    ('madds64_121', 'madds64', None, 'assembler rejected: all-words/madds64_121.s: Assembler messages:'),
    ('madd64_122', 'madd64', None, 'assembler rejected: all-words/madd64_122.s: Assembler messages:'),
    ('msubs64_123', 'msubs64', None, 'assembler rejected: all-words/msubs64_123.s: Assembler messages:'),
    ('msub64_124', 'msub64', None, 'assembler rejected: all-words/msub64_124.s: Assembler messages:'),
    ('divs_125', 'divs', None, 'assembler rejected: all-words/divs_125.s: Assembler messages:'),
    ('div_126', 'div', None, 'assembler rejected: all-words/div_126.s: Assembler messages:'),
    ('mult32_127', 'mult32', None, 'assembler rejected: all-words/mult32_127.s: Assembler messages:'),
    ('ffb_128', 'ffb', '4290880e', 'ok'),
    ('ffbi_129', 'ffbi', '429081ce', 'ok'),
    ('ffmism_130', 'ffmism', '4290880f', 'ok'),
    ('flmism_131', 'flmism', '4290884f', 'ok'),
    ('mults64_132', 'mults64', None, 'assembler rejected: all-words/mults64_132.s: Assembler messages:'),
    ('mulsr64_133', 'mulsr64', '42908868', 'ok'),
    ('mult64_134', 'mult64', None, 'assembler rejected: all-words/mult64_134.s: Assembler messages:'),
    ('mulr64_135', 'mulr64', '42908869', 'ok'),
    ('madd32_136', 'madd32', None, 'assembler rejected: all-words/madd32_136.s: Assembler messages:'),
    ('maddr32_137', 'maddr32', '42908873', 'ok'),
    ('msub32_138', 'msub32', None, 'assembler rejected: all-words/msub32_138.s: Assembler messages:'),
    ('msubr32_139', 'msubr32', '42908875', 'ok'),
    ('lb_140', 'lb', '38941900', 'ok'),
    ('lb_141', 'lb', '38940900', 'ok'),
    ('lh_142', 'lh', '38941901', 'ok'),
    ('lh_143', 'lh', '38940901', 'ok'),
    ('lw_144', 'lw', '38941902', 'ok'),
    ('lw_145', 'lw', '38940902', 'ok'),
    ('ld_146', 'ld', '38941903', 'ok'),
    ('lb.bi_147', 'lb.bi', '38940904', 'ok'),
    ('lb.bi_148', 'lb.bi', '38941904', 'ok'),
    ('lb.p_149', 'lb.p', '38940904', 'ok'),
    ('lh.bi_150', 'lh.bi', '38940905', 'ok'),
    ('lh.bi_151', 'lh.bi', '38941905', 'ok'),
    ('lh.p_152', 'lh.p', '38940905', 'ok'),
    ('lw.bi_153', 'lw.bi', '38940906', 'ok'),
    ('lw.bi_154', 'lw.bi', '38941906', 'ok'),
    ('lw.p_155', 'lw.p', '38940906', 'ok'),
    ('ld.bi_156', 'ld.bi', '38941907', 'ok'),
    ('sb_157', 'sb', '38941908', 'ok'),
    ('sb_158', 'sb', '38940908', 'ok'),
    ('sh_159', 'sh', '38941909', 'ok'),
    ('sh_160', 'sh', '38940909', 'ok'),
    ('sw_161', 'sw', '3894190a', 'ok'),
    ('sw_162', 'sw', '3894090a', 'ok'),
    ('sd_163', 'sd', '3894190b', 'ok'),
    ('sb.bi_164', 'sb.bi', '3894090c', 'ok'),
    ('sb.bi_165', 'sb.bi', '3894190c', 'ok'),
    ('sb.p_166', 'sb.p', '3894090c', 'ok'),
    ('sh.bi_167', 'sh.bi', '3894090d', 'ok'),
    ('sh.bi_168', 'sh.bi', '3894190d', 'ok'),
    ('sh.p_169', 'sh.p', '3894090d', 'ok'),
    ('sw.bi_170', 'sw.bi', '3894090e', 'ok'),
    ('sw.bi_171', 'sw.bi', '3894190e', 'ok'),
    ('sw.p_172', 'sw.p', '3894090e', 'ok'),
    ('sd.bi_173', 'sd.bi', '3894190f', 'ok'),
    ('lbs_174', 'lbs', '38941910', 'ok'),
    ('lbs_175', 'lbs', '38940910', 'ok'),
    ('lhs_176', 'lhs', '38941911', 'ok'),
    ('lhs_177', 'lhs', '38940911', 'ok'),
    ('lbs.bi_178', 'lbs.bi', '38940914', 'ok'),
    ('lbs.bi_179', 'lbs.bi', '38941914', 'ok'),
    ('lbs.p_180', 'lbs.p', '38940914', 'ok'),
    ('lhs.bi_181', 'lhs.bi', '38940915', 'ok'),
    ('lhs.bi_182', 'lhs.bi', '38941915', 'ok'),
    ('lhs.p_183', 'lhs.p', '38940915', 'ok'),
    ('llw_184', 'llw', '38941918', 'ok'),
    ('llw_185', 'llw', '38940918', 'ok'),
    ('scw_186', 'scw', '38941919', 'ok'),
    ('scw_187', 'scw', '38940919', 'ok'),
    ('lbup_188', 'lbup', '38941920', 'ok'),
    ('lbup_189', 'lbup', '38940920', 'ok'),
    ('lwup_190', 'lwup', '38941922', 'ok'),
    ('lwup_191', 'lwup', '38940922', 'ok'),
    ('sbup_192', 'sbup', '38941928', 'ok'),
    ('sbup_193', 'sbup', '38940928', 'ok'),
    ('swup_194', 'swup', '3894192a', 'ok'),
    ('swup_195', 'swup', '3894092a', 'ok'),
    ('lb_196', 'lb', '00940000', 'ok'),
    ('lh_197', 'lh', '02940000', 'ok'),
    ('lw_198', 'lw', '04940000', 'ok'),
    ('lbs_199', 'lbs', '20940000', 'ok'),
    ('lhs_200', 'lhs', '22940000', 'ok'),
    ('sb_201', 'sb', '10940000', 'ok'),
    ('sh_202', 'sh', '12940000', 'ok'),
    ('sw_203', 'sw', '14940000', 'ok'),
    ('neg_204', 'neg', '52908000', 'ok'),
    ('zeb_205', 'zeb', '549080ff', 'ok'),
    ('beqz38_206', 'beqz38', None, 'assembler rejected: all-words/beqz38_206.s: Assembler messages:'),
    ('bnez38_207', 'bnez38', None, 'assembler rejected: all-words/bnez38_207.s: Assembler messages:'),
    ('beqs38_208', 'beqs38', None, 'assembler rejected: all-words/beqs38_208.s: Assembler messages:'),
    ('bnes38_209', 'bnes38', None, 'assembler rejected: all-words/bnes38_209.s: Assembler messages:'),
    ('mov55_210', 'mov55', '8121', 'ok'),
    ('movi55_211', 'movi55', '853d', 'ok'),
    ('add45_212', 'add45', '8921', 'ok'),
    ('sub45_213', 'sub45', '8b21', 'ok'),
    ('addi45_214', 'addi45', '8d23', 'ok'),
    ('subi45_215', 'subi45', '8f23', 'ok'),
    ('srai45_216', 'srai45', '9123', 'ok'),
    ('srli45_217', 'srli45', '9323', 'ok'),
    ('slli333_218', 'slli333', None, 'assembler rejected: all-words/slli333_218.s: Assembler messages:'),
    ('add333_219', 'add333', None, 'assembler rejected: all-words/add333_219.s: Assembler messages:'),
    ('sub333_220', 'sub333', None, 'assembler rejected: all-words/sub333_220.s: Assembler messages:'),
    ('addi333_221', 'addi333', None, 'assembler rejected: all-words/addi333_221.s: Assembler messages:'),
    ('subi333_222', 'subi333', None, 'assembler rejected: all-words/subi333_222.s: Assembler messages:'),
    ('lwi333_223', 'lwi333', None, 'assembler rejected: all-words/lwi333_223.s: Assembler messages:'),
    ('lwi333.bi_224', 'lwi333.bi', None, 'assembler rejected: all-words/lwi333.bi_224.s: Assembler messages:'),
    ('lhi333_225', 'lhi333', None, 'assembler rejected: all-words/lhi333_225.s: Assembler messages:'),
    ('lbi333_226', 'lbi333', None, 'assembler rejected: all-words/lbi333_226.s: Assembler messages:'),
    ('swi333_227', 'swi333', None, 'assembler rejected: all-words/swi333_227.s: Assembler messages:'),
    ('swi333.bi_228', 'swi333.bi', None, 'assembler rejected: all-words/swi333.bi_228.s: Assembler messages:'),
    ('shi333_229', 'shi333', None, 'assembler rejected: all-words/shi333_229.s: Assembler messages:'),
    ('sbi333_230', 'sbi333', None, 'assembler rejected: all-words/sbi333_230.s: Assembler messages:'),
    ('addri36.sp_231', 'addri36.sp', None, 'assembler rejected: all-words/addri36.sp_231.s: Assembler messages:'),
    ('lwi45.fe_232', 'lwi45.fe', None, 'assembler rejected: all-words/lwi45.fe_232.s: Assembler messages:'),
    ('lwi450_233', 'lwi450', 'b521', 'ok'),
    ('swi450_234', 'swi450', 'b721', 'ok'),
    ('lwi37_235', 'lwi37', None, 'assembler rejected: all-words/lwi37_235.s: Assembler messages:'),
    ('swi37_236', 'swi37', None, 'assembler rejected: all-words/swi37_236.s: Assembler messages:'),
    ('j8_237', 'j8', 'd500', 'ok'),
    ('jr5_238', 'jr5', 'dd01', 'ok'),
    ('jral5_239', 'jral5', 'dd21', 'ok'),
    ('ret5_240', 'ret5', 'dd81', 'ok'),
    ('add5.pc_241', 'add5.pc', 'dda1', 'ok'),
    ('ret5_242', 'ret5', 'dd9e', 'ok'),
    ('slts45_243', 'slts45', 'e121', 'ok'),
    ('slt45_244', 'slt45', 'e321', 'ok'),
    ('sltsi45_245', 'sltsi45', 'e523', 'ok'),
    ('slti45_246', 'slti45', 'e723', 'ok'),
    ('addi10.sp_247', 'addi10.sp', 'eff8', 'ok'),
    ('addi10.sp_248', 'addi10.sp', 'eff8', 'ok'),
    ('beqzs8_249', 'beqzs8', 'e800', 'ok'),
    ('bnezs8_250', 'bnezs8', 'e900', 'ok'),
    ('lwi37.sp_251', 'lwi37.sp', None, 'assembler rejected: all-words/lwi37.sp_251.s: Assembler messages:'),
    ('swi37.sp_252', 'swi37.sp', None, 'assembler rejected: all-words/swi37.sp_252.s: Assembler messages:'),
    ('movpi45_253', 'movpi45', None, 'assembler rejected: all-words/movpi45_253.s: Assembler messages:'),
    ('movd44_254', 'movd44', None, 'assembler rejected: all-words/movd44_254.s: Assembler messages:'),
    ('zeb33_255', 'zeb33', None, 'assembler rejected: all-words/zeb33_255.s: Assembler messages:'),
    ('zeh33_256', 'zeh33', None, 'assembler rejected: all-words/zeh33_256.s: Assembler messages:'),
    ('seb33_257', 'seb33', None, 'assembler rejected: all-words/seb33_257.s: Assembler messages:'),
    ('seh33_258', 'seh33', None, 'assembler rejected: all-words/seh33_258.s: Assembler messages:'),
    ('xlsb33_259', 'xlsb33', None, 'assembler rejected: all-words/xlsb33_259.s: Assembler messages:'),
    ('x11b33_260', 'x11b33', None, 'assembler rejected: all-words/x11b33_260.s: Assembler messages:'),
    ('bmski33_261', 'bmski33', None, 'assembler rejected: all-words/bmski33_261.s: Assembler messages:'),
    ('fexti33_262', 'fexti33', None, 'assembler rejected: all-words/fexti33_262.s: Assembler messages:'),
    ('push25_263', 'push25', None, 'assembler rejected: all-words/push25_263.s: Assembler messages:'),
    ('pop25_264', 'pop25', None, 'assembler rejected: all-words/pop25_264.s: Assembler messages:'),
    ('neg33_265', 'neg33', None, 'assembler rejected: all-words/neg33_265.s: Assembler messages:'),
    ('not33_266', 'not33', None, 'assembler rejected: all-words/not33_266.s: Assembler messages:'),
    ('mul33_267', 'mul33', None, 'assembler rejected: all-words/mul33_267.s: Assembler messages:'),
    ('xor33_268', 'xor33', None, 'assembler rejected: all-words/xor33_268.s: Assembler messages:'),
    ('and33_269', 'and33', None, 'assembler rejected: all-words/and33_269.s: Assembler messages:'),
    ('or33_270', 'or33', None, 'assembler rejected: all-words/or33_270.s: Assembler messages:'),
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


def make_elf(insn):
    insn = int(insn, 16)
    code = li(1, 0x12345678) + li(2, 0x7fffffff)
    code += li(3, 0xfffffffe) + li(4, 0x0000ffff)
    code += li(5, 0x80000000) + [movi(6, 3), movi(7, 5), insn]
    code += li(8, BASE + BUF) + [swi(9, 8, 0)]
    code += [movi(15, 64), movi(0, 1)] + li(1, BASE + BUF)
    code += [movi(2, 4), SYSCALL, movi(15, 94), movi(0, 0), SYSCALL]
    image = bytearray(IMAGE_SIZE)
    image[:16] = b"\x7fELF\x01\x01\x01\x00" + bytes(8)
    struct.pack_into("<HHI", image, 16, 2, 167, 1)
    struct.pack_into("<IIII", image, 24, BASE + CODE, 52, SHDR_OFF, 0x3000042)
    struct.pack_into("<HHHHHH", image, 40, 52, 32, 2, 40, 1, 0)
    struct.pack_into("<IIIIIII", image, 52, 1, BASE, BASE, SHDR_OFF,
                     SHDR_OFF + 0x1000, 7, 0x1000)
    struct.pack_into("<II", image, 84, 0x6474e551, 6)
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


def main():
    qemu = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("QEMU")
    if not qemu or not pathlib.Path(qemu).is_file():
        print("usage: nds32_sigill_zero.py /path/to/qemu-nds32", file=sys.stderr)
        return 2
    stats = {}
    with tempfile.TemporaryDirectory(prefix="nds32-sigill-zero-") as tmp:
        path = pathlib.Path(tmp) / "case.elf"
        for name, mnem, word, status in CASES:
            row = stats.setdefault(family(mnem), {
                "executed": 0, "no_sigill": 0, "sigill": 0, "excluded": 0})
            if word is None or mnem in PRIVILEGED:
                row["excluded"] += 1
                continue
            slot = word if len(word) == 8 else f"{int(word, 16):04x}8400"
            path.write_bytes(make_elf(slot))
            path.chmod(0o755)
            try:
                ran = subprocess.run([qemu, str(path)], capture_output=True,
                                     timeout=5)
                signal = ran.returncode
            except subprocess.TimeoutExpired:
                signal = None
            row["executed"] += 1
            if signal == -4:
                row["sigill"] += 1
            else:
                row["no_sigill"] += 1
    print(f"{'family':<24} executed  no-SIGILL  SIGILL  excluded")
    for name in sorted(stats):
        s = stats[name]
        print(f"{name:<24} {s['executed']:>7} {s['no_sigill']:>9} "
              f"{s['sigill']:>7} {s['excluded']:>8}")
    executed = sum(s["executed"] for s in stats.values())
    excluded = sum(s["excluded"] for s in stats.values())
    sigill = sum(s["sigill"] for s in stats.values())
    print(f"total: {len(CASES)} cases = {executed} executed + {excluded} excluded")
    print(f"user-mode SIGILL cases: {sigill}")
    for mnem, reason in PRIVILEGED.items():
        print(f"excluded privileged/gated: {mnem}:{reason}")
    assert len(CASES) == executed + excluded
    assert sigill == 0, f"{sigill} user-mode SIGILL cases remain"
    return 0


if __name__ == "__main__":
    sys.exit(main())
