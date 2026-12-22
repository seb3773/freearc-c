// Licensed under the Apache License, Version 2.0 <LICENSE-APACHE or
// https://www.apache.org/licenses/LICENSE-2.0> or the MIT license
// <LICENSE-MIT or https://opensource.org/licenses/MIT>, at your
// option. This file may not be copied, modified, or distributed
// except according to those terms.

use std::collections::BinaryHeap;

use unchecked_index::UncheckedIndex;

use crate::unchecked;

pub struct HuffmanTable {
    pub code_lens: UncheckedIndex<Vec<u8>>,
    pub max_code_len: u8,
}

impl HuffmanTable {
    pub fn new(huffman_table: Vec<u8>, max_code_len: u8) -> Self {
        assert!(max_code_len <= 16);
        Self {
            code_lens: unchecked!(huffman_table),
            max_code_len,
        }
    }

    pub fn try_new(huffman_table: Vec<u8>, max_code_len: u8) -> std::io::Result<Self> {
        if max_code_len > 16 || huffman_table.iter().any(|&l| l > max_code_len) {
            return Err(std::io::ErrorKind::InvalidData.into());
        }
        Ok(Self {
            code_lens: unchecked!(huffman_table),
            max_code_len,
        })
    }

    pub fn new_from_sym_weights(sym_weights: &[u32], max_code_len: u8) -> Self {
        #[derive(Clone, Copy, Eq, PartialEq, Ord)]
        struct HeapNode {
            weight: u32,
            index: u16,
        }

        impl PartialOrd for HeapNode {
            fn partial_cmp(&self, other: &Self) -> Option<std::cmp::Ordering> {
                Some(other.cmp(self)) // reversed comparison
            }
        }

        struct Node {
            weight: u32,
            child1: u16,
            child2: u16,
        }
        let mut nodes = unchecked!(
            (0..sym_weights.len())
                .map(|sym| Node {
                    weight: sym_weights[sym],
                    child1: 0,
                    child2: 0,
                })
                .collect::<Vec<_>>()
        );

        loop {
            let mut node_heap: BinaryHeap<HeapNode> = BinaryHeap::from_iter(
                (0..nodes.len() as u16)
                    .filter(|&i| sym_weights[i as usize] > 0)
                    .map(|i| HeapNode {
                        weight: nodes[i as usize].weight,
                        index: i,
                    }),
            );
            if node_heap.len() <= 1 {
                let mut code_lens = vec![0u8; sym_weights.len()];
                if let Some(node) = node_heap.pop() {
                    code_lens[node.index as usize] = 1;
                    return Self::new(code_lens, 1);
                }
                return Self::new(code_lens, 0);
            }
            // construct huffman tree
            while node_heap.len() > 1 {
                let node1 = node_heap.pop().unwrap();
                let node2 = node_heap.pop().unwrap();
                let weight1 = node1.weight;
                let weight2 = node2.weight;
                nodes.push(Node {
                    weight: weight1 + weight2,
                    child1: node1.index,
                    child2: node2.index,
                });
                let new_index = nodes.len() as u16 - 1;
                node_heap.push(HeapNode {
                    weight: weight1 + weight2,
                    index: new_index,
                });
            }

            // extract code lengths
            let mut code_lens = vec![0u8; nodes.len()];
            for i in (sym_weights.len()..nodes.len()).rev() {
                code_lens[nodes[i].child1 as usize] = code_lens[i] + 1;
                code_lens[nodes[i].child2 as usize] = code_lens[i] + 1;
            }
            code_lens.truncate(sym_weights.len());

            // if code lens are too long, shrink them
            let cur_max_code_len = *code_lens.iter().max().unwrap();
            if cur_max_code_len > max_code_len {
                let shrink_factor = 1 << (cur_max_code_len - max_code_len);
                nodes.truncate(sym_weights.len());
                nodes
                    .iter_mut()
                    .filter(|node| node.weight > 0)
                    .for_each(|node| node.weight = (node.weight / shrink_factor).max(1));
                continue;
            }
            return Self::new(code_lens, cur_max_code_len);
        }
    }
}

pub struct HuffmanEncoding {
    pub encodings: UncheckedIndex<Vec<(u16, u16)>>, // code, code_len
}

impl HuffmanEncoding {
    pub fn from_huffman_table(huffman_table: &HuffmanTable) -> Self {
        Self::try_from_huffman_table(huffman_table).expect("invalid HuffmanTable")
    }

    pub fn try_from_huffman_table(huffman_table: &HuffmanTable) -> std::io::Result<Self> {
        let code_lens = &huffman_table.code_lens;
        let mut encodings = unchecked!(vec![(0, 0); code_lens.len()]);
        let mut bits: u32 = 0;
        let mut current_bits_len: u8 = 1;

        let mut ordered_syms = (0..code_lens.len())
            .filter(|&i| code_lens[i] > 0)
            .map(|i| i as u16)
            .collect::<Vec<_>>();

        ordered_syms.sort_unstable_by_key(|&sym| (code_lens[sym as usize], sym));
        for &sym in &ordered_syms {
            let cl = code_lens[sym as usize];
            if cl > huffman_table.max_code_len || cl < current_bits_len {
                return Err(std::io::ErrorKind::InvalidData.into());
            }
            let shift = cl - current_bits_len;
            if shift > 0 {
                bits <<= shift;
                current_bits_len += shift;
            }
            if bits >= (1u32 << current_bits_len) {
                return Err(std::io::ErrorKind::InvalidData.into());
            }
            encodings[sym as usize] = (bits as u16, cl as u16);
            bits += 1;
        }
        Ok(Self { encodings })
    }
}

pub struct HuffmanDecoding {
    pub decodings: UncheckedIndex<Vec<(u16, u16)>>, // sym, code_len
    pub max_code_len: u8,
}

impl HuffmanDecoding {
    #[allow(dead_code)]
    pub fn from_huffman_table(huffman_table: &HuffmanTable) -> Self {
        Self::try_from_huffman_table(huffman_table).expect("invalid HuffmanTable")
    }

    pub fn try_from_huffman_table(huffman_table: &HuffmanTable) -> std::io::Result<Self> {
        let encoding = HuffmanEncoding::try_from_huffman_table(huffman_table)?;
        let encodings = &encoding.encodings;
        let max_code_len = huffman_table.max_code_len;
        if max_code_len > 16 {
            return Err(std::io::ErrorKind::InvalidData.into());
        }
        let tbl_len = 1usize << max_code_len;
        let mut decodings = unchecked!(vec![(0, 0); tbl_len]);

        for (sym, &(code, code_len)) in encodings.iter().enumerate() {
            if code_len > 0 {
                if code_len > max_code_len as u16 {
                    return Err(std::io::ErrorKind::InvalidData.into());
                }
                let rest_bits_len = max_code_len as u16 - code_len;
                let span = 1usize << rest_bits_len;
                let base = (code as usize) << rest_bits_len;
                if base.checked_add(span).map_or(true, |end| end > tbl_len) {
                    return Err(std::io::ErrorKind::InvalidData.into());
                }
                decodings[base..base + span].fill((sym as u16, code_len));
            }
        }
        Ok(Self {
            decodings,
            max_code_len,
        })
    }
}
